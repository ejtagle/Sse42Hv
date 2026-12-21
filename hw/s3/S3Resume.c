/** @file
  S3 resume support: restart the hypervisor BEFORE control returns to
  the OS (v0.19.0).

  The OS must never resume execution without the hypervisor running
  (its saved image depends on emulated instructions), but S3 - suspend
  to RAM - is a valuable power feature.  This module makes S3 SAFE
  instead of refused.

  Mechanism (PI S3 boot-script dispatch), split into three phases by v42:

    At driver entry S3ResumePrepare() records the plan (FADT/DSDT/scan, park
    slots); before the launch S3ResumeArm() builds the park/VMX state; in guest
    mode, after the launch, S3ResumeFinish() registers a DISPATCH entry in the
    firmware's S3 boot script via EFI_S3_SAVE_STATE_PROTOCOL.  The entry points
    at the RELOCATED IMAGE COPY's S3VmxReArm() (reserved memory: RAM
    self-refresh preserves it through S3 and the OS never reclaims it).  During
    S3 resume, OVMF's standalone boot-script executor (64-bit long mode,
    dedicated stack, S3Nvs identity page tables) replays the script and calls us
    BEFORE the wake-vector transfer.  S3VmxReArm() then:

      1. re-enables VMX on the BSP (IA32_FEATURE_CONTROL is re-locked
         if the S3 reset cleared it, CR4.VMXE, VMXON with the
         preserved VMXON region),
      2. VMCLEARs + VMPTRLDs the BSP's preserved VMCS and re-launches
         the executor's own context as a VMX guest via the standard
         capture-and-launch trampoline - the rest of the boot script
         and the wake-vector jump then happen INSIDE non-root, so the
         OS wakes under the hypervisor,
      3. INIT-SIPI-SIPIs every AP to a real-mode park stub in a
         reserved page below 1 MiB.  The stub VMXONs the AP and
         VMLAUNCHes its park VMCS - a 16-bit compatibility-mode guest
         whose only code is "set flag; hlt".  The OS's own later
         INIT-SIPI-SIPI therefore exits into the existing
         HandleInit/HandleSipi machinery exactly like a cold boot.

  S3 entry path (HandleIoInstruction): when armed, an S3-typed sleep
  write performs the clean VMX teardown and then the real OUT - the
  machine genuinely suspends.  When NOT armed (no save-state protocol,
  low-page allocation failed, ...), the v0.18.0 refusal stands.

  Why the park stub lives below 1 MiB: a SIPI vector V starts the AP in
  real mode at CS.base = V<<12, so an 8-bit vector reaches any 4 KiB page
  in the first MiB (0x00000-0xFF000) - the first 64 KiB is only the
  selector<<4 window, not the reach of the vector.  Clover/SeaBIOS also
  has no free page left below 64 KiB at driver entry (measured).  The
  page is allocated at driver entry as EfiReservedMemoryType (the OS can
  never use or move it) and its content survives S3 via self-refresh.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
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
#include "Emulator.h"
#include "S3Wake.h"
#include "Sse42HvPanic.h"

//
// AcpiSleep.c: apply the S3 sleep-state policy (\_S3 kept or renamed out) from
// a FINAL armed state.  DxeMain.c carries its own forward declaration for the
// same function; Internal.h does not declare it, and S3ApplyAcpiPolicy() below
// is the one place the shared S3 path calls it.
//
VOID
Sse42HvAcpiApplyS3Policy (
  IN BOOLEAN  Armed
  );

//
// Forward declaration.  S3VmxReArm is defined further down in this file, but
// the PI-path registration in S3ResumeFinish() references it before the
// compiler has seen its definition.
//
VOID
S3VmxReArm (
  VOID
  );

//
// S3 wake chain (legacy firmware, no PI S3 stack).  Defined below with the
// stub/block machinery; S3WakeChainPublish() and S3WakeChainPrepare() are
// referenced before that point (and from DxeMain.c).
//
VOID
EFIAPI
S3WakeChainEntry (
  IN UINTN  WakePage
  );

VOID
S3WakeChainPrepare (
  VOID
  );

//
// The FADT walker lives with the S3 test trigger at the bottom of this file; the
// wake-chain arming path (ReadyToBoot) needs it earlier.
//
STATIC
UINT8 *
S3FindFadt (
  VOID
  );

/**
  Diagnostic (the sub-1-MiB OOM hunt): walk the live UEFI memory map and print
  every descriptor below 1 MiB plus a free-conventional-page count for that
  window.  DEBUG_ERROR so it survives the shipped PcdDebugPrintErrorLevel
  (0x80080000 = ERROR|EVENT).  See the declaration in Internal.h.
**/
EFI_STATUS
Sse42HvDumpSub1MMap (
  IN CONST CHAR8  *Tag
  )
{
  EFI_STATUS                 Status;
  UINT32                     DescriptorVersion;
  UINTN                      MapSize;
  UINTN                      MapKey;
  UINTN                      DescriptorSize;
  UINTN                      DescriptorCount;
  VOID                       *Map;
  UINTN                      Index;
  CONST EFI_MEMORY_DESCRIPTOR *Descriptor;
  UINTN                      FreePagesBelow1M;
  CHAR8                      TypeChar;

  //
  // GetMemoryMap has no descriptor-count output (this EDK2's signature is
  // size/map/key/DescriptorSize/DescriptorVersion).  Passing a count pointer
  // lands it in DescriptorVersion, so the count is derived the standard way:
  // MapSize / DescriptorSize.  The core ZeroMem()s the buffer, so any trailing
  // padding descriptor is all-zero and is skipped below.
  //
  MapSize           = 0;
  DescriptorVersion = 0;
  Status = gBS->GetMemoryMap (
                  &MapSize,
                  NULL,
                  &MapKey,
                  &DescriptorSize,
                  &DescriptorVersion
                  );
  if (Status != EFI_BUFFER_TOO_SMALL) {
    //
    // A map that fits in zero bytes is not a thing; any other status means the
    // map cannot be read right now, so the dump is simply skipped.
    //
    return EFI_NOT_FOUND;
  }
  Map = AllocatePool (MapSize);
  if (Map == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  Status = gBS->GetMemoryMap (
                  &MapSize,
                  Map,
                  &MapKey,
                  &DescriptorSize,
                  &DescriptorVersion
                  );
  if (EFI_ERROR (Status)) {
    FreePool (Map);
    return Status;
  }
  if (DescriptorSize == 0) {
    FreePool (Map);
    return EFI_DEVICE_ERROR;
  }
  DescriptorCount = MapSize / DescriptorSize;

  FreePagesBelow1M = 0;
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv][MEM] %a: sub-1-MiB memory map (%u descriptors total, map key 0x%lx)\n",
          Tag, (UINT32)DescriptorCount, (UINT64)MapKey));
  for (Index = 0; Index < DescriptorCount; Index++) {
    Descriptor = (CONST EFI_MEMORY_DESCRIPTOR *)
                 ((CONST UINT8 *)Map + Index * DescriptorSize);
    //
    // Trailing padding is all-zero (Type 0 / start 0 / 0 pages); no real
    // descriptor occupies zero pages at physical 0, so this is padding only.
    //
    if ((Descriptor->Type == 0) && (Descriptor->PhysicalStart == 0) &&
        (Descriptor->NumberOfPages == 0)) {
      continue;
    }
    if (Descriptor->PhysicalStart >= 0x100000ULL) {
      continue;
    }
    switch (Descriptor->Type) {
      case EfiConventionalMemory:  TypeChar = 'C'; break;  // free
      case EfiReservedMemoryType:  TypeChar = 'R'; break;
      case EfiLoaderCode:          TypeChar = 'L'; break;
      case EfiLoaderData:          TypeChar = 'l'; break;
      case EfiBootServicesCode:    TypeChar = 'B'; break;
      case EfiBootServicesData:    TypeChar = 'b'; break;
      case EfiRuntimeServicesCode: TypeChar = 'r'; break;
      case EfiRuntimeServicesData: TypeChar = 'd'; break;
      case EfiACPIReclaimMemory:   TypeChar = 'A'; break;
      case EfiACPIMemoryNVS:        TypeChar = 'N'; break;
      case EfiPersistentMemory:    TypeChar = 'P'; break;
      case EfiUnacceptedMemoryType:TypeChar = 'U'; break;
// (EfiSoftReserved does not exist in this EDK2 tree - removed)
      case EfiMemoryMappedIO:      TypeChar = 'M'; break;
      case EfiMemoryMappedIOPortSpace: TypeChar = 'P'; break;
      case EfiPalCode:             TypeChar = 'C'; break;
      default:                     TypeChar = '?'; break;
    }
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv][MEM] %a:   %c 0x%08lx..0x%08lx (%lu page(s)) type=%u\n",
            Tag, TypeChar,
            (UINT64)Descriptor->PhysicalStart,
            (UINT64)(Descriptor->PhysicalStart +
                     EFI_PAGES_TO_SIZE (Descriptor->NumberOfPages) - 1),
            (UINT64)Descriptor->NumberOfPages, (UINT32)Descriptor->Type));
    if (Descriptor->Type == EfiConventionalMemory) {
      FreePagesBelow1M += Descriptor->NumberOfPages;
    }
  }
  FreePool (Map);
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv][MEM] %a: free conventional pages below 1 MiB: %lu\n",
          Tag, (UINT64)FreePagesBelow1M));
  return EFI_SUCCESS;
}


//
// ---------------------------------------------------------------------------
// Park-slot layout (256 bytes per AP, inside one reserved page <1 MiB).
// The stub code is position-independent: it addresses its parameters at
// fixed offsets within its own 256-byte slot (real mode, DS=CS), so the
// same template is copied into every slot with only the two physical
// pointers patched.
// ---------------------------------------------------------------------------
//
#define PARK_SLOT_SIZE         0x200
#define PARK_SLOT_CODE_OFF     0x00    // real-mode + 64-bit stub (template copy)
//
// Fixed layout of one park slot.  The assembly template emits its data fields
// at exactly these offsets with '. = S3ParkStubTemplate + N' directives, so the
// C side and the stub cannot drift apart and a stub that outgrows the code
// window fails the BUILD instead of silently executing patched-over bytes.
//
// NOTE the history: the parameters used to sit at 0x40 while the template was
// already 87 bytes long, so the pointer patches landed inside the stub's own
// instruction stream (the VMXON displacement at 0x40, the VMPTRLD/VMLAUNCH
// tail).  The AP then executed patched-out garbage instead of VMXON/VMLAUNCH.
//
#define PARK_SLOT_CODE_MAX     0x100   // code window: 0x00 .. 0xFF
#define PARK_SLOT_PARAMS_OFF   0x100   // start of the stub's parameter block
#define PARK_SLOT_VMXON_OFF    0x100   // qword: VMXON region physical address
#define PARK_SLOT_VMCS_OFF     0x108   // qword: park VMCS physical address
#define PARK_SLOT_FLAG_OFF     0x110   // byte: park flag (stub writes 1 before VMLAUNCH)
#define PARK_SLOT_CR0_OFF      0x114   // dword: CR0 the stub loads (PE|PG|NE|...)
#define PARK_SLOT_CR3_OFF      0x118   // dword: identity PML4 the stub loads
#define PARK_SLOT_CR4_OFF      0x11C   // dword: CR4 the stub loads (PAE|VMXE|SSE)
#define PARK_SLOT_GUEST_OFF    0x120   // 16-bit compatibility-mode park code
#define PARK_SLOT_GDT_OFF      0x140   // 0x28B: GDT copy (0x08 64-bit code, 0x10 data)
#define PARK_SLOT_GDTR_OFF     0x170   // 6B: GDTR (limit 0x27, base = slot + GDT_OFF)
#define PARK_SLOT_RSP_OFF      0x180   // qword: guest RSP (park code uses no stack)
#define PARK_SLOT_FARPTR_OFF   0x188   // 6B: 16:32 far pointer to the 64-bit entry

//
// The park guest code, hand-assembled (it runs as a 16-bit
// compatibility-mode VMX guest; a .code16 blob here would be executed
// in protected mode where the assembler's real-mode assumptions do not
// apply, so the bytes are explicit):
//
//   2E C6 06 10 01 01   mov byte cs:[0x110], 1    ; park flag
//   F4                  hlt                        ; IF=0: park until
//   EB FD               jmp $-2                    ;   INIT/SIPI/NMI
//
// With the park VMCS entering in the WAIT_FOR_SIPI activity state this code
// never executes (the stub publishes the flag instead); it is the HLT fallback
// for parts whose IA32_VMX_MISC bit 8 is clear.
//
// The AP is (re)started by the OS's INIT-SIPI-SIPI later; a SIPI to a VMX
// non-root CPU parked in WAIT_FOR_SIPI VM-exits (reason 4), so the hypervisor
// stays in control of the wake exactly like on a cold boot.
//
STATIC CONST UINT8  mParkGuestCode[] = {
  0x2E, 0xC6, 0x06, 0x10, 0x01, 0x01,
  0xF4,
  0xEB, 0xFD,
};

//
// ---------------------------------------------------------------------------
// Park stub: template copied to slot+0x00.  Runs on an AP right after our SIPI
// (CS.base = slot page, DS = CS) and must be self-sufficient from a COLD CPU
// RESET: the S3 resume resets every CPU, so the AP comes back in WAIT_FOR_SIPI
// with IA32_FEATURE_CONTROL locked (Bochs keeps it locked across the reset),
// CR4 = 0 and CR0.PG = 0.
//
//   1. fast A20, then IA32_FEATURE_CONTROL: lock with VMX-outside-SMX ONLY if
//      the lock bit is still clear.  An unconditional write is a #GP once the
//      MSR is locked ("WRMSR: MSR_IA32_FEATURE_CONTROL is read only") and the
//      AP triple-faults the box - measured.
//   2. CR4 = PAE + VMXE + SSE state, CR3 = the host block's identity PML4
//      (reserved memory that survives S3), EFER.LME = 1, CR0 = PE|PG|NE|...
//   3. lgdt + a 32-bit far jump into a 64-bit code segment.  THIS IS REQUIRED:
//      Bochs (like the SDM's "VMX instructions are not supported in
//      compatibility/legacy modes for some implementations") rejects every VMX
//      instruction in 16-bit compatibility mode with #UD.  Measured: the
//      `vmxon` at RIP 0x43 raised #UD -> #GP -> triple fault and reset the
//      machine exactly 37 us after the SIPI.
//   4. in 64-bit mode: publish the park flag, then VMXON / VMCLEAR / VMPTRLD /
//      VMLAUNCH the park VMCS (built by S3BuildParkSlots for this AP).  The
//      VMCLEAR is what makes the launch independent of the VMCS memory's
//      previous life: the launch state is stored IN the VMCS, so a park VMCS
//      that was current on this AP when an earlier S3 entry parked it is still
//      "launched" in RAM after the reset (the CPU's own state is cleared, the
//      memory is not).  Without it VMLAUNCH VMfailsValid ("VMLAUNCH with
//      non-clear VMCS") - measured on the second flat-WinPE S3 cycle.  Success
//      enters the park guest; on any VMX failure (ZF=VMfailValid,
//      CF=VMfailInvalid) the flag is retracted and the CPU halts in root mode.
//
// The park VMCS enters in the WAIT_FOR_SIPI activity state (see
// VmxSetupVmcsParkGuest), so on this CPU class the guest never executes and the
// OS's post-resume SIPI is the reason-4 VM exit HandleSipi turns into the OS
// trampoline launch - the same shape cold boot uses.  The flag write here is
// therefore the only park evidence; the 16-bit guest code is the fallback for
// parts without IA32_VMX_MISC bit 8.
//
// Everything data-like lives at PARK_SLOT_* offsets pinned by
// '. = S3ParkStubTemplate + N' below; S3BuildParkSlots fills the values and
// refuses to arm if the code grows past PARK_SLOT_CODE_MAX.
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
  // it.
  //
  // Port 0x92 (System Control Port A): bit 1 = A20 enable, bit 0 = FAST RESET.
  // Bit 0 is WRITE-ONLY on many chipsets and reads back 1 (or 0xFF), so the
  // old `orb $0x02` + `outb` wrote the reset bit back and reset the machine
  // instead of parking - inside the 16-bit stub, before any log line.  Linux
  // (arch/x86/boot/a20.c, enable_a20_fast) does
  //     port_a |= 0x02; port_a &= ~0x01;   /* Do not reset machine */
  // and the OSDev A20 page requires the same `and $0xFE` before the `out`.
  // Clear bits 0 AND 1 (0xFC), then set A20.
  //
  // Also test bit 1 first and skip the write entirely when A20 is already on:
  // the OSDev recommendation, and the only safe behaviour on boards where
  // 0x92 has some other function.  A write-only bit 0 that reads back 1 makes
  // the `testb` see "A20 already enabled" (0xFF) and take the no-write path.
  //
  "  inb  $0x92, %al\n"
  "  testb $0x02, %al\n"
  "  jnz  3f\n"
  "  andb $0xFC, %al\n"        // clear the fast-reset bit (and A20)
  "  orb  $0x02, %al\n"        // enable A20
  "  outb %al, $0x92\n"
  "3:\n"
  //
  // IA32_FEATURE_CONTROL (0x3A): lock (bit 0) + VMX outside SMX (bit 2), but
  // only when it is not locked already (a second write is a #GP).
  //
  "  movl $0x3A, %ecx\n"
  "  rdmsr\n"
  "  testl $0x1, %eax\n"
  "  jnz  1f\n"
  "  orl  $0x5, %eax\n"
  "  wrmsr\n"
  "1:\n"
  //
  // CR4 (PAE + VMXE + SSE state), CR3 (identity PML4), EFER.LME, CR0
  // (PE|PG|...).  PAE before paging, LME before PG (that is when IA-32e mode is
  // entered); the far jump below turns compatibility mode into 64-bit mode.
  //
  "  movl 0x11C, %eax\n"       // CR4
  "  movl %eax, %cr4\n"
  "  movl 0x118, %eax\n"       // CR3 = identity PML4
  "  movl %eax, %cr3\n"
  "  movl $0xC0000080, %ecx\n"
  "  rdmsr\n"
  "  orl  $0x100, %eax\n"      // EFER.LME
  "  wrmsr\n"
  "  movl 0x114, %eax\n"       // CR0 (PE|PG|NE|ET|CD|NW)
  "  movl %eax, %cr0\n"
  "  lgdtl 0x170\n"            // GDTR: limit 0x27, base = slot + 0x140
  "  data32 ljmp *0x188\n"     // 16:32 far pointer -> 64-bit entry below
  ".code64\n"
  ".globl S3ParkStubEntry64\n"
  "S3ParkStubEntry64:\n"
  //
  // RIP-relative references: long mode ignores the segment bases, so the only
  // thing that reaches this slot's data fields is an address derived from RIP
  // (the template is copied contiguously, so the assembled displacements stay
  // valid).  Absolute 0x110 would be a linear address in low RAM instead.
  //
  "  movb $0x01, S3ParkFlag(%rip)\n"    // park flag
  "  vmxon S3ParkVmxonPtr(%rip)\n"      // VMXON region phys (64-bit)
  "  jz   2f\n"
  "  jc   2f\n"
  //
  // VMCLEAR before VMPTRLD: the launch state lives in the VMCS MEMORY, which
  // S3 preserves, while the S3 reset clears only the CPU's own state.  A park
  // VMCS that was current on this AP when the previous S3 entry parked it (the
  // AP runs on it after a resume - see S3RebuildParkVmcs) is therefore still
  // LAUNCHED in RAM, and VMLAUNCH on it VMfailsValid ("VMLAUNCH with non-clear
  // VMCS"; measured on the second flat-WinPE S3 cycle).  The S3 re-arm rebuilds
  // and clears the VMCS from the BSP too; this makes the stub itself never
  // assume its launch state, whatever path started it.
  //
  "  vmclear S3ParkVmcsPtr(%rip)\n"     // launch state must be CLEAR
  "  jz   2f\n"
  "  jc   2f\n"
  "  vmptrld S3ParkVmcsPtr(%rip)\n"     // park VMCS phys (64-bit)
  "  jz   2f\n"
  "  jc   2f\n"
  "  vmlaunch\n"                        // -> park guest (WAIT_FOR_SIPI, or flag + hlt)
  "2:\n"                                //    VM-entry failure: ZF/CF set
  "  movb $0x00, S3ParkFlag(%rip)\n"    //    retract the park flag
  "  hlt\n"
  "  jmp 2b\n"
  //
  // Data fields, pinned to the PARK_SLOT_* offsets.
  //
  ". = S3ParkStubTemplate + 0x100\n"
  ".globl S3ParkVmxonPtr\n"
  "S3ParkVmxonPtr: .quad 0\n"
  ".globl S3ParkVmcsPtr\n"
  "S3ParkVmcsPtr:  .quad 0\n"
  ".globl S3ParkFlag\n"
  "S3ParkFlag:     .byte 0\n"
  "  .balign 4\n"
  ".globl S3ParkCr0\n"
  "S3ParkCr0:      .long 0\n"
  ".globl S3ParkCr3\n"
  "S3ParkCr3:      .long 0\n"
  ".globl S3ParkCr4\n"
  "S3ParkCr4:      .long 0\n"
  "  . = S3ParkStubTemplate + 0x120\n"                       // park guest code
  ".globl S3ParkGuest\n"
  "S3ParkGuest:    .space 0x10\n"
  "  . = S3ParkStubTemplate + 0x140\n"                       // GDT copy
  ".globl S3ParkGdt\n"
  "S3ParkGdt:      .space 0x28\n"
  "  . = S3ParkStubTemplate + 0x170\n"                       // GDTR
  ".globl S3ParkGdtr\n"
  "S3ParkGdtr:     .word 0\n  .long 0\n"
  "  . = S3ParkStubTemplate + 0x180\n"                       // guest RSP
  ".globl S3ParkRsp\n"
  "S3ParkRsp:      .quad 0\n"
  "  . = S3ParkStubTemplate + 0x188\n"                       // 16:32 far pointer
  ".globl S3ParkFarPtr\n"
  "S3ParkFarPtr:   .long 0\n  .word 0\n"
  ".globl S3ParkStubTemplateEnd\n"
  "S3ParkStubTemplateEnd:\n"
  ".code64\n"
  );

extern UINT8  S3ParkStubTemplate[];
extern UINT8  S3ParkStubTemplateEnd[];
extern UINT8  S3ParkStubEntry64[];
extern UINT8  S3ParkVmxonPtr[];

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
//   0x158 qword  CR4 to run with (the BSP's, so the AP enters VMX in the same
//                environment - OSFXSR/OSXMMEXCPT included - and the VM-exit
//                trampoline's XMM spill cannot #UD on it)
//   0x160        S3ApStartStubTemplateEnd - end of the span CopyMem copies;
//                every offset above is pinned with a '. =' so a field that
//                grows into the next one fails to assemble instead of
//                silently overlapping it.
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
  // v53 (audit F-09): use the SAME safe port-0x92 sequence as
  // S3ParkStubTemplate (v46).  Port 0x92 bit 0 is FAST RESET and is
  // WRITE-ONLY on many chipsets, reading back 1 (or 0xFF).  The old
  // `inb; orb $0x02; outb` therefore wrote the reset bit back and could
  // reset the machine inside this 16-bit stub, before any log line.  Test
  // A20 first and skip the write when it is already on; otherwise clear
  // bits 0 AND 1 (0xFC) before setting A20 - Linux's enable_a20_fast and
  // the OSDev A20 sequence both require the `and $0xFE`.
  //
  "  inb  $0x92, %al\n"
  "  testb $0x02, %al\n"
  "  jnz  3f\n"
  "  andb $0xFC, %al\n"        // clear FAST RESET (and A20)
  "  orb  $0x02, %al\n"        // enable A20
  "  outb %al, $0x92\n"
  "3:\n"
  "  lgdtl 0x140\n"
  "  lidtl 0x148\n"
  //
  // CR4 comes from the BSP, not from this CPU's post-reset value.  The AP must
  // enter long mode in the SAME environment the BSP is running in: the VM-exit
  // trampoline spills XMM registers with movdqu, which is #UD unless
  // CR4.OSFXSR/OSXMMEXCPT are set, and the AP's VMCS host-state CR4 is taken
  // from this value at VmxInitializeForCpu time.  Setting only PAE here left
  // the self-started AP with CR4 = PAE|VMXE, so the very first VM exit it took
  // (the INIT probe) #UD'd inside the host trampoline and the AP died in VMX
  // root - which looked like "the INIT never woke the CPU".  Copy the BSP's CR4
  // (which includes PAE/OSFXSR/OSXMMEXCPT/PGE) exactly like a firmware AP
  // inherits the firmware's control-register environment.
  //
  "  movl 0x158, %eax\n"      // BSP CR4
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
  //
  // v21 audit: the sequential layout above used to put S3ApStartGdtr at 0x138
  // and S3ApStartIdtr at 0x13E, but the stub's own `lgdtl 0x140` / `lidtl
  // 0x148` and the C-side AP_SELF_START_OFF_GDTR/IDTR write the runtime
  // fields at 0x140/0x148.  The two symbols were unused so nothing broke, but
  // the assembler's view of the layout did not match the bytes the stub
  // reads.  Pin the runtime-patched fields with '. =' (same technique as
  // S3ParkStubTemplate), so the assembler layout *is* the runtime layout and
  // the end marker below really bounds every field: a future field that grows
  // into the next pinned slot makes the assembler fail ("attempt to move .org
  // backwards") instead of silently overlapping it.
  //
  ". = S3ApStartStubTemplate + 0x140\n"
  ".globl S3ApStartGdtr\n"
  "S3ApStartGdtr: .space 6\n"
  ". = S3ApStartStubTemplate + 0x148\n"
  ".globl S3ApStartIdtr\n"
  "S3ApStartIdtr: .space 6\n"
  //
  // 0x150 = AP_SELF_START_CONTEXT (8 bytes), 0x158 = CR4 (8 bytes).  Both are
  // written by Sse42HvApSelfStart after CopyMem, so they only need to be part
  // of the copied span; reserve them explicitly to pin the end at 0x160.
  //
  ". = S3ApStartStubTemplate + 0x150\n"
  "  .space 8\n"
  ". = S3ApStartStubTemplate + 0x158\n"
  "  .space 8\n"
  ". = S3ApStartStubTemplate + 0x160\n"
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

  //
  // CR4.VMXE must stay SET in the VMCS guest CR4: it is a fixed-1 bit in
  // IA32_VMX_CR4_FIXED0, so a guest CR4 with it cleared fails VM entry's
  // fixed-bit consistency check ("VMENTER FAIL: VMCS guest invalid CR4",
  // measured on the 2-CPU Clover wake).  The guest must not *see* it - that is
  // what CR4_READ_SHADOW below is for (VMXE is host-owned through
  // VMCS_CR4_GUEST_HOST_MASK, exactly like the normal launch path).
  //
  Cr0 = AsmReadCr0 ();           // PE|PG|NE stay (fixed-1 bits honoured)
  Cr4 = AsmReadCr4 ();           // VMXE included (fixed-1 in CR4_FIXED0)

  VMX_WRITE_OR_FAIL (VMCS_CR0_GUEST_HOST_MASK, 0);
  VMX_WRITE_OR_FAIL (VMCS_CR4_GUEST_HOST_MASK, (UINTN)SSE42HV_GUEST_CR4_HOST_MASK);
  VMX_WRITE_OR_FAIL (VMCS_CR0_READ_SHADOW, Cr0);
  VMX_WRITE_OR_FAIL (VMCS_CR4_READ_SHADOW, VmxGuestCr4Shadow (Cr4, 0));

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
  //
  // H-2: this AP's own guest TSS slot (its VME redirection bitmap), not the
  // one page every vCPU used to share.
  //
  VMX_WRITE_OR_FAIL (VMCS_GUEST_TR_BASE,
                     (UINTN)VmxHostTssForCpu ((UINTN)(Ctx - gVmxContext), TRUE));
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
  //
  // Guest activity state: the cold-boot park shape, not ACTIVE.
  //
  // The S3 reset restarts every AP in the native WAIT_FOR_SIPI state.  Our
  // re-arm SIPIs it into this stub, and the state this VM entry leaves it in
  // decides the whole post-resume CPU bring-up:
  //
  //   * WAIT_FOR_SIPI (IA32_VMX_MISC bit 8 set - Bochs, and every VT-x part
  //     that supports the state): the guest executes NOTHING, the AP stays
  //     suspended under VMX in exactly the state an INIT leaves an AP in, and
  //     the OS's own post-resume SIPI arrives as the reason-4 VM exit
  //     HandleSipi turns into the OS trampoline launch.  This is the shape the
  //     cold-boot AP self-start uses (VmxSetupVmcsGuest), and it is what makes
  //     "Enabling non-boot CPUs" work after the wake.
  //
  //   * ACTIVE (bit 8 clear): the park guest sets the flag and HLTs; a SIPI
  //     delivered to a halted guest does not VM-exit on such a part, so the
  //     post-resume bring-up then relies on the OS's INIT being intercepted
  //     (HandleInit's SipiPark branch) instead of on the SIPI.
  //
  // Measured failure this fixes (2-CPU Clover, b635f38): with the park left in
  // ACTIVE -> guest HLT, the OS's post-resume INIT reset CPU1 (Bochs logged
  // "cpu software reset") and the following SIPI started it NATIVELY at the
  // kernel trampoline; CPU1 executed a real POPCNT, #UD'd in __bitmap_weight
  // (no hypervisor left to emulate SSE4.2) and the guest panicked with
  // "Attempted to kill the idle task" - the BSP never got CPU1 back.
  //
  VMX_WRITE_OR_FAIL (VMCS_GUEST_ACTIVITY_STATE,
                     gVmxHostBlock.VmxMiscWaitForSipiHw
                       ? GUEST_ACTIVITY_WAIT_FOR_SIPI
                       : GUEST_ACTIVITY_ACTIVE);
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
  UINT64            Start;

  IcrHiReg = (volatile UINT32 *)(ApicBase + LAPIC_ICR_HIGH_OFF);
  IcrLoReg = (volatile UINT32 *)(ApicBase + LAPIC_ICR_LOW_OFF);

  *IcrHiReg = DestApicId << 24;
  *IcrLoReg = IcrLow;

  //
  // v48 (audit F-11): the bound is TIME, not a loop count.  The old
  // 20,000,000-iteration loop was ~70-100 ms of VMX root with IF=0 on a
  // wedged LAPIC, and scaled with the host clock.  ~1 ms at the conservative
  // 3.2 GHz tick rate is enough for an architectural ICR handshake and never
  // holds root for a SIPI window.
  //
  Start = AsmReadTsc ();
  for (Spin = 0; Spin < 20000000; Spin++) {
    if ((*IcrLoReg & LAPIC_DELIVERY_BUSY) == 0) {
      return TRUE;
    }
    if ((AsmReadTsc () - Start) >= Sse42HvTscMsToTicks (1)) {
      break;
    }
    CpuPause ();
  }

  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] S3: ICR delivery stuck for ~1 ms (dest APIC %u, ICR 0x%x)\n",
          DestApicId, IcrLow));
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
// which enters long mode in the BSP's own environment (CR0/CR3/CR4 copied from
// the BSP, paging on) and calls the normal ApVmxEntry.  The AP therefore runs
// the exact MP bring-up path OVMF's StartupAllAPs uses (VmxInitializeForCpu ->
// VMXON), and because SelfStarted is published before the start, its VMLAUNCH
// enters the guest in the WAIT_FOR_SIPI activity state - the state the
// INIT-SIPI protocol is built around - instead of ACTIVE.  The AP then executes
// nothing until a SIPI arrives; that SIPI is a reason-4 VM exit which
// HandleSipi turns into the OS trampoline launch.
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
#define AP_SELF_START_OFF_CR4        0x158
#define AP_SELF_START_STACK_PAGES    4

STATIC UINTN  mApSelfStartPage[SSE42HV_MAX_VCPU];   ///< 4 KiB stub page per self-started AP

/**
  Start one AP the firmware never brought up.

  Sends INIT-SIPI-SIPI to ApicId; the stub runs on the AP and calls
  EntryPoint (the ApVmxEntry wrapper) in 64-bit mode.  The AP VMXONs and
  launches itself, and this function waits (bounded) for the AP to report
  that VMX is up on it (gVmxContext[CpuIndex].SelfStartPhase == 1) or that
  the bring-up failed (== 2).  With WAIT_FOR_SIPI supported the AP is parked
  in that activity state at VMLAUNCH and executes no guest code at all;
  without it, the AP falls back to the HLT park the INIT kick can wake.

  Every failure is benign: the AP is left parked or halted by the stub, the
  caller keeps it out of the MP map and the MADT, and the boot continues on
  the BSP.

  @param[in] CpuIndex    Dense driver CPU index the AP will report.
  @param[in] ApicId      Its initial APIC ID (from the firmware MADT).
  @param[in] EntryPoint  C entry point to run on the AP in 64-bit mode.

  @retval EFI_SUCCESS  The AP reached VMX non-root (parked for its SIPI).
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
  UINT64                  Deadline;
  AP_SELF_START_CONTEXT  *Context;
  UINT64                  Cr3;
  UINT64                  Cr0;
  VMX_CPU_CONTEXT        *Ctx;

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
  *(UINT64 *)(Slot + AP_SELF_START_OFF_CR4)   = AsmReadCr4 () | BIT5;  // PAE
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
  // Publish the park mode BEFORE the AP is started: its VmxInitializeForCpu
  // reads SelfStarted (across its own ZeroMem) and launches itself into
  // WAIT_FOR_SIPI instead of ACTIVE when the hardware supports that state.
  // The AP runs ApVmxEntry from the ORIGINAL image, so the original context is
  // what it reads; the relocated copy (which the VM-exit handlers read) is
  // synced by the caller after the start.
  //
  // SipiPark/WaitForSipi are part of the same pre-launch publication: the AP
  // can take a VM exit (the INIT that started it is latched and delivered as
  // the first exit after VMLAUNCH) before this function returns, and
  // HandleInit/HandleSipi classify that exit from these flags.  Publishing
  // them afterwards left a window in which the state machine saw a cold AP
  // with no park record.  VmxInitializeForCpu preserves them across its
  // ZeroMem for exactly this reason.
  //
  Ctx = &gVmxContext[CpuIndex];
  Ctx->SelfStarted      = TRUE;
  Ctx->SelfStartVector  = (UINT8)((UINTN)Slot >> 12);
  Ctx->SelfStartPhase   = 0;
  Ctx->ProbeSipiPending = 0;
  Ctx->SipiAckCount     = 0;
  Ctx->SipiPark         = TRUE;
  Ctx->WaitForSipi      = TRUE;
  VmxHostSyncCpuState (CpuIndex);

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
  // window, so this must be a pure busy wait.  v48 (audit F-11): the wait is
  // explicitly time-bounded (10 ms), with the iteration cap kept only as a
  // backstop for a broken TSC.
  //
  Deadline = AsmReadTsc () + Sse42HvTscMsToTicks (10);
  for (Spin = 0; Spin < 2000000; Spin++) {
    if ((INT64)(AsmReadTsc () - Deadline) >= 0) {
      break;
    }
    CpuPause ();
  }
  if (!LapicSendIpi (ApicBase, ApicId, IPI_SIPI ((UINT32)Ctx->SelfStartVector)) ||
      !LapicSendIpi (ApicBase, ApicId, IPI_SIPI ((UINT32)Ctx->SelfStartVector))) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] AP self-start: SIPI to APIC %u stuck - AP not started\n",
            ApicId));
    return EFI_TIMEOUT;
  }

  //
  // Bounded handshake for the start itself: the AP runs its whole
  // VmxInitialize (and prints it on COM2) before it reaches VMLAUNCH, so wait
  // for SelfStartPhase to be published instead of sleeping.  1 = VMX is up on
  // the AP and the launch is imminent, 2 = the bring-up failed and the AP is
  // parked in VMX root.
  //
  // v56 (audit M-7): TSC-bounded (2 s) as well as iteration-bounded.  The old
  // loop was 400,000 x 1,000 CpuPause() iterations with no deadline - over a
  // second on a fast host and effectively unbounded on a preempted one.  The
  // budget is generous for an AP that also prints its whole VmxInitialize over
  // the 115200-baud serial line.
  //
  Deadline = AsmReadTsc () + Sse42HvTscMsToTicks (2000);
  for (Spin = 0; Spin < 400000; Spin++) {
    if (Ctx->SelfStartPhase != 0) {
      break;
    }
    if ((INT64)(AsmReadTsc () - Deadline) >= 0) {
      break;
    }
    for (i = 0; i < 1000; i++) {
      CpuPause ();
    }
  }
  if (Ctx->SelfStartPhase == 1) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] AP self-start: CPU%lu (APIC %u) VMX is up - "
            "SIPI page 0x%lx vector=0x%lx, INIT-SIPI-SIPI accepted, park=%a\n",
            (UINT64)CpuIndex, ApicId, (UINT64)(UINTN)Slot,
            (UINT64)Ctx->SelfStartVector,
            (Ctx->SelfStarted && gVmxHostBlock.VmxMiscWaitForSipiHw)
              ? "WAIT_FOR_SIPI" : "HLT"));
    mApSelfStartPage[CpuIndex] = (UINTN)Slot;
    return EFI_SUCCESS;
  }

  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] AP self-start: CPU%lu (APIC %u) did not reach VMX non-root "
          "(phase=%u flag=%u) - leaving it out of the MP map and the MADT\n",
          (UINT64)CpuIndex, ApicId, (UINT32)Ctx->SelfStartPhase,
          Context->Flag));
  return EFI_DEVICE_ERROR;
}

//
//
// ===========================================================================
// S3 wake chain - LEGACY firmware, i.e. firmware with no PI S3 stack
// (no EFI_S3_SAVE_STATE_PROTOCOL, so nothing of S3Resume2Pei / the boot-script
// executor exists to call S3VmxReArm).  Design: docs/S3_WAKE_CHAIN_DESIGN.md
// sections 4.5, 5.3-5.7; milestones M2 (stub reaches C), M3 (VMXON +
// VMLAUNCH into a VM86 guest) and M4 (the guest is the OS's own wake vector).
//
//   pre-sleep (SLP_EN trap)             post-reset (the platform jumps to us)
//   -----------------------             -------------------------------------
//   read the OS's FACS vector     --->  wake block (reserved RAM, finding F1)
//   publish OUR < 1 MiB stub            stage 1: 16-bit real mode -> long mode
//   WBINVD, VMXOFF, real OUT            stage 2: 64-bit C
//                                       stage 3: VMXON, VMCLEAR/VMPTRLD, then
//                                                VMLAUNCH into a VM86 guest
//                                                whose entry is the OS vector
//
// Finding F1 is the reason the block exists: the FACS is a handoff to the
// platform, and the OS saves/restores ACPI NVS across S3, so the stub must
// NEVER re-read the FACS to find the OS vector.  The block is the only channel
// between the two halves of the mechanism.
//
// Everything here runs from the RELOCATED IMAGE COPY (reserved memory) on the
// wake side; the trap side runs from the copy too (it is the post-EBS VM-exit
// context).  No UEFI boot services are used after the trap.
// ===========================================================================
//

//
// The wake block: a fixed-offset structure inside the < 1 MiB wake page, so the
// 16-bit stub can reach it with DS = CS (base = page, 16-bit offsets).
//
//   0x000  stage 1 (16-bit) + stage 2 (32-bit) + stage 3 (64-bit) code; the
//          FACS waking vector points at page + 0, so the platform's real-mode
//          entry lands on `cli`
//   0x200  WAKE_BLOCK (fields below; offsets relative to the page)
//   0x280  GDT (4 descriptors: null, 64-bit code 0x08, data 0x10, 32-bit code)
//   0x2C0  GDTR (6 bytes)      0x2C8 IDTR (6 bytes)
//   0x2E0  stack top          0x2E8 C entry              0x2F0 ctx (= page)
//   0xF00  initial 16-bit SP (the stack grows down toward 0x2F8 at most)
//
// The assembler constants are EMITTED FROM THESE MACROS (see S3WakeStubAsm
// below), so the C writer and the 16-bit code can never drift apart.
//
#define S3_WAKE_PAGE_SIZE       0x1000
//
// The wake-block ABI (S3_WAKE_BLOCK_OFF and S3_WB_*) lives in S3Wake.h: the
// AMD-V wake entry reads the backend tag and the stashed vectors from the same
// block, so the layout cannot be private to this file.
//
#define S3_WAKE_GDT_OFF         0x0280
#define S3_WAKE_GDTR_OFF        0x02C0
#define S3_WAKE_IDTR_OFF        0x02C8
#define S3_WAKE_STACK_OFF       0x02E0
#define S3_WAKE_ENTRY_OFF       0x02E8
#define S3_WAKE_CTX_OFF         0x02F0
#define S3_WAKE_STACK_TOP       0x0F00  ///< 16-bit SP the stub starts with

//
// CR0 the guest is told it has while it runs in VM86 / real mode.  This is the
// architectural reset value (ET|CD|NW, PE=0, PG=0) - what the OS's wake code
// reads back with `mov %cr0,%eax`, and therefore what makes its PE=1 write look
// like a real-mode -> protected-mode transition.
//
#define S3_WAKE_REAL_CR0        SSE42HV_S3_WAKE_REAL_CR0

//
// Emit the block/GDT offsets used by the 16-bit code as assembler symbols.
// XSTR() stringifies the macro VALUE, so the assembler always sees the numbers
// above.
//
#define S3_STR_(x)  #x
#define S3_XSTR_(x) S3_STR_(x)

__asm__ (
  ".set S3W_WB_LO, "     S3_XSTR_ (S3_WAKE_BLOCK_OFF + S3_WB_MAGIC_LO) "\n"
  ".set S3W_WB_HI, "     S3_XSTR_ (S3_WAKE_BLOCK_OFF + S3_WB_MAGIC_HI) "\n"
  ".set S3W_GDTR, "      S3_XSTR_ (S3_WAKE_GDTR_OFF) "\n"
  ".set S3W_IDTR, "      S3_XSTR_ (S3_WAKE_IDTR_OFF) "\n"
  ".set S3W_CR0, "       S3_XSTR_ (S3_WAKE_BLOCK_OFF + S3_WB_CR0) "\n"
  ".set S3W_CR4, "       S3_XSTR_ (S3_WAKE_BLOCK_OFF + S3_WB_CR4) "\n"
  ".set S3W_PML4, "      S3_XSTR_ (S3_WAKE_BLOCK_OFF + S3_WB_PML4) "\n"
  ".set S3W_STACK_TOP, " S3_XSTR_ (S3_WAKE_STACK_TOP) "\n"
  );

//
// Entry breadcrumbs.  Every stage writes one byte to COM1 (0x3F8) through this
// tiny real-mode subroutine, so a stub that dies between two of them is
// localised exactly - there is no other channel before the hypervisor is back.
// Letters: A = entered, M = block magic ok, G = descriptor tables loaded,
// 4 = CR4 (PAE), P = CR3 (identity PML4), E = EFER.LME, C = CR0 (paging on),
// L = 64-bit stage entered, K = calling the C stage; F = failure (halt).
//
__asm__ (
  ".code16\n"
  ".align 4\n"
  ".globl S3WakeStubTemplate\n"
  "S3WakeStubTemplate:\n"
  "  cli\n"
  "  cld\n"
  "  movw %cs, %ax\n"
  "  movw %ax, %ds\n"
  "  movw %ax, %es\n"
  "  movw %ax, %ss\n"
  "  movw $S3W_STACK_TOP, %sp\n"
  "  movb $0x41, %al\n"          // 'A' - we are running
  "  call 3f\n"
  //
  // The block must be there before anything else is touched: a magic mismatch
  // means the page was clobbered (or the FACS vector was not ours).
  //
  "  movl S3W_WB_LO, %eax\n"
  "  cmpl $0x4B573353, %eax\n"
  "  jne 2f\n"
  "  movl S3W_WB_HI, %eax\n"
  "  cmpl $0x314B4C42, %eax\n"
  "  jne 2f\n"
  "  movb $0x4D, %al\n"          // 'M' - magic ok
  "  call 3f\n"
  //
  // Fast A20 before any > 1 MiB access (the page tables, the arena and the
  // relocated image are all above it).  ACPI says the platform hands us A20 on;
  // we do not assume it, exactly like the park and AP-start stubs.
  //
  // v53 (audit F-09): this was still the unsafe `inb; orb $0x02; outb` form.
  // Bit 0 of port 0x92 (FAST RESET) is write-only and reads back 1 on many
  // chipsets, so OR-ing A20 in wrote the reset bit back and could reset the
  // machine during the wake.  Test A20 and take the no-write path when it is
  // already on; otherwise clear bits 0 AND 1 before setting A20, exactly like
  // S3ParkStubTemplate (v46) and Linux's enable_a20_fast.
  //
  "  inb  $0x92, %al\n"
  "  testb $0x02, %al\n"
  "  jnz  6f\n"
  "  andb $0xFC, %al\n"        // clear FAST RESET (and A20)
  "  orb  $0x02, %al\n"        // enable A20
  "  outb %al, $0x92\n"
  "6:\n"
  "  lgdtl S3W_GDTR\n"
  "  lidtl S3W_IDTR\n"
  "  movb $0x47, %al\n"          // 'G' - descriptor tables loaded
  "  call 3f\n"
  "  movl S3W_CR4, %eax\n"       // PAE (+ whatever CR4_FIXED0 requires)
  "  movl %eax, %cr4\n"
  "  movb $0x34, %al\n"          // '4'
  "  call 3f\n"
  "  movl S3W_PML4, %eax\n"      // identity PML4 (paging is still off)
  "  movl %eax, %cr3\n"
  "  movb $0x50, %al\n"          // 'P'
  "  call 3f\n"
  "  movl $0xC0000080, %ecx\n"
  "  rdmsr\n"
  "  orl  $0x100, %eax\n"        // EFER.LME
  "  wrmsr\n"
  "  movb $0x45, %al\n"          // 'E'
  "  call 3f\n"
  "  movl S3W_CR0, %eax\n"       // PE|PG|NE|... (from the block)
  "  movl %eax, %cr0\n"
  "  movb $0x43, %al\n"          // 'C'
  "  call 3f\n"
  //
  // Enter the 64-bit stage with an IMMEDIATE far jump, the form the AP SIPI
  // trampoline proves on this platform (`ljmpl $__KERNEL_CS,$pa_startup_64`).
  // The indirect form (`jmp far [mem]`) was measured to fault here: the stub
  // printed M,G,4,P,E,C and then triple-faulted at the jump, so the transition
  // is re-encoded with the offset patched into the instruction by C.
  //
  //  66 EA <off32> <sel16>
  //
  "  .byte 0x66, 0xEA\n"
  ".globl S3WakeStubFarOff\n"
  "S3WakeStubFarOff:\n"
  "  .long 0\n"
  "  .word 0x0018\n"          // 32-bit code: the 16->32->64 path the SIPI trampoline proves
  // Everything below up to the .code64 switch is 16-bit code.  It MUST stay
  // before that switch: GAS would otherwise encode `movw $imm,%dx` and
  // `decw %si` with 66 operand-size prefixes, which desynchronises the
  // instruction stream in real mode (measured: the stub spun with no output).
  //
  // Failure path: print 'F' and halt.  Never fall through to the OS image on
  // bare metal - running the OS's wake code without the hypervisor is worse
  // than a hung machine.
  //
  "2:\n"
  "  movw $0x3F8, %dx\n"
  "  movb $0x46, %al\n"          // 'F'
  "  outb %al, %dx\n"
  "1:\n"
  "  hlt\n"
  "  jmp 1b\n"
  //
  // Breadcrumb writer: AL -> COM1.  Clobbers DX, BX, SI (nothing in stage 1
  // uses them).  Polls LSR.THRE before every byte: the platform reset leaves
  // the 16550 with its FIFO off, so a byte written while the THR is still busy
  // is simply lost.
  //
  "3:\n"
  "  movb %al, %bl\n"
  "  movw $0x3FD, %dx\n"          // LSR (port 0x3FD does not fit in an imm8)
  "  movw $0xFFFF, %si\n"
  "4:\n"
  "  inb  %dx, %al\n"
  "  testb $0x20, %al\n"
  "  jnz  5f\n"
  "  decw %si\n"
  "  jnz  4b\n"
  "5:\n"
  "  movw $0x3F8, %dx\n"
  "  movb %bl, %al\n"
  "  outb %al, %dx\n"
  "  ret\n"
  //
  // 32-bit compatibility stage.  The 16-bit stage jumps HERE (selector 0x18,
  // a D=1/L=0 code segment) and this stub performs the final 64-bit jump -
  // the same two-step transition the AP SIPI trampoline proves on this
  // platform (`ljmpl $__KERNEL32_CS, ...` then `ljmpl $__KERNEL_CS, ...`).
  // A single 16-bit -> 64-bit far jump triple-faulted here (measured: the
  // stub printed M,G,4,P,E,C and reset).
  //
  ".globl S3WakeStubEntry32\n"
  "S3WakeStubEntry32:\n"
  ".code32\n"
  "  movw $0x10, %ax\n"
  "  movw %ax, %ds\n"
  "  movw %ax, %es\n"
  "  movw %ax, %ss\n"
  // NO stack load here.  This stage runs with CS.base = 0 (selector 0x18) at an
  // ABSOLUTE offset the C writer patched into the far jump, so a stack field can
  // only be addressed through a value that is not known at assembly time.  The
  // RIP-relative form does not exist in 32-bit mode (it was a compile error:
  // "register %rip is only available in 64-bit mode"), and an absolute
  // relocation would point at the TEMPLATE's link-time address, not at the copy
  // in the wake page.  The 64-bit stage that follows loads RSP from the block,
  // which is where the stack is actually needed, so this stage stays
  // memory-free and therefore position-independent.
  //
  // Poll LSR.THRE before the byte: the platform reset leaves the 16550 without a
  // FIFO, so a byte written while the THR is still shifting out is DISCARDED.
  // Measured: the unpolled '3'/'L' bytes never appeared, which made a working
  // stub look like it had died two stages earlier.
  //
  "  movw $0x3FD, %dx\n"          // LSR (0x3FD does not fit in an imm8 port)
  //
  // v56/hw: BOUNDED wait.  A board with no serial port at all can leave LSR
  // reading 0 for every access; the old unconditional `jz 1b` would then stop
  // the S3 wake stub forever.  The 16-bit stage above already counts; these
  // two poll sites now do the same.  0xFFFF iterations of a port read is
  // ~65 ms worst case - bounded, and irrelevant when a UART does answer.
  //
  "  movw $0xFFFF, %cx\n"
  "1:\n"
  "  inb  %dx, %al\n"
  "  testb $0x20, %al\n"
  "  jnz  2f\n"
  "  decw %cx\n"
  "  jnz  1b\n"
  "2:\n"
  "  movw $0x3F8, %dx\n"
  "  movb $0x33, %al\n"          // '3' - 32-bit compatibility mode
  "  outb %al, %dx\n"
  "  .byte 0xEA\n"                // jmp far ptr16:32 (immediate), offset patched by C
  ".globl S3WakeStubFar64\n"
  "S3WakeStubFar64:\n"
  "  .long 0\n"
  "  .word 0x0008\n"
  //
  // 64-bit stage.
  //
  // 64-bit stage: entered through the 16:32 far pointer above.
  //
  ".globl S3WakeStubEntry64\n"
  "S3WakeStubEntry64:\n"
  ".code64\n"
  "  movw $0x10, %ax\n"
  "  movw %ax, %ds\n"
  "  movw %ax, %es\n"
  "  movw %ax, %ss\n"
  "  movq S3WakeStubStack(%rip), %rsp\n"
  "  movw $0x3FD, %dx\n"          // LSR: see the '3' note above
  // v56/hw: bounded (R8D is scratch here; RCX still holds nothing yet).
  "  movl $0xFFFF, %r8d\n"
  "1:\n"
  "  inb  %dx, %al\n"
  "  testb $0x20, %al\n"
  "  jnz  2f\n"
  "  decl %r8d\n"
  "  jnz  1b\n"
  "2:\n"
  "  movw $0x3F8, %dx\n"
  "  movb $0x4C, %al\n"          // 'L' - long mode
  "  outb %al, %dx\n"
  "  movq S3WakeStubCtx(%rip), %rcx\n"
  //
  // The first-argument register depends on the toolchain ABI (rcx for the
  // Microsoft x64 ABI this driver is built with - CLANGPDB - and rdi for
  // SysV).  Put the context in BOTH: whichever the callee reads is correct,
  // and the other is a caller-saved scratch register it will never touch.
  //
  "  movq %rcx, %rdi\n"
  //
  // ORDER MATTERS: the 'K' breadcrumb goes out BEFORE the C entry is loaded into
  // RAX.  AL is the low byte of RAX, so loading the entry first and then writing
  // 'K' (0x4B) into AL calls entry|0x4B instead of entry - measured on the rig:
  // entry 0x3F07D6A2 became 0x3F07D64B, the call landed inside
  // S3PublishArmState (the function laid out just before S3WakeChainEntry) and
  // the machine triple-faulted with a #GP there, never reaching the C stage.
  //
  "  movw $0x3FD, %dx\n"          // LSR: see the '3' note above
  // v56/hw: bounded.  Do NOT use ECX/RCX here - it carries the context
  // pointer the C stage is about to receive.  R8D is pure scratch.
  "  movl $0xFFFF, %r8d\n"
  "1:\n"
  "  inb  %dx, %al\n"
  "  testb $0x20, %al\n"
  "  jnz  2f\n"
  "  decl %r8d\n"
  "  jnz  1b\n"
  "2:\n"
  "  movw $0x3F8, %dx\n"
  "  movb $0x4B, %al\n"          // 'K' - calling the C stage
  "  outb %al, %dx\n"
  "  movq S3WakeStubEntry(%rip), %rax\n"
  "  call *%rax\n"
  "9:\n"
  "  hlt\n"
  "  jmp 9b\n"
  ". = S3WakeStubTemplate + " S3_XSTR_ (S3_WAKE_STACK_OFF) "\n"
  ".globl S3WakeStubStack\n"
  "S3WakeStubStack: .quad 0\n"
  ". = S3WakeStubTemplate + " S3_XSTR_ (S3_WAKE_ENTRY_OFF) "\n"
  ".globl S3WakeStubEntry\n"
  "S3WakeStubEntry: .quad 0\n"
  ". = S3WakeStubTemplate + " S3_XSTR_ (S3_WAKE_CTX_OFF) "\n"
  ".globl S3WakeStubCtx\n"
  "S3WakeStubCtx: .quad 0\n"
  ".globl S3WakeStubTemplateEnd\n"
  "S3WakeStubTemplateEnd:\n"
  ".code64\n"
  );
extern UINT8  S3WakeStubTemplate[];
extern UINT8  S3WakeStubTemplateEnd[];
extern UINT8  S3WakeStubEntry64[];
extern UINT8  S3WakeStubFarOff[];
extern UINT8  S3WakeStubEntry32[];
extern UINT8  S3WakeStubFar64[];

STATIC UINTN  mS3WakePage;          ///< physical == virtual (below 1 MiB, identity mapped)
STATIC UINTN  mS3WakePdpt32;        ///< isolated 32-bit PAE PDPT for the wake guest (F6)
//
// v56 (audit H-9): how many times S3WakeChainPrepare() has run, to distinguish
// the driver-entry attempt (tables may still appear) from the final ReadyToBoot
// attempt.  File-scope like every other piece of S3 state, instead of a
// function-local STATIC that was invisible to the rest of the phase machine.
//
STATIC UINTN  mS3WakePrepareCalls;

/**
  Build (or rebuild) the contents of the wake page: stub template, GDT, GDTR,
  IDTR, far pointer, stack top.  Everything that depends on the block's runtime
  values is written by S3WakeChainPublish().

  @param[in] Page      Physical (== virtual) address of the wake page.
  @param[in] Pml4Phys  Identity PML4 the stub switches to.
  @param[in] Fresh     TRUE at boot: zero the page and copy the whole template.
                       FALSE at an S3 entry: refresh only the stub code
                       (0x000..0x200), far pointers, tables and fields, and
                       leave the stack area (0x200..0xFFF) alone.  See below.
**/
STATIC
VOID
S3WakeBuildPage (
  IN UINTN    Page,
  IN UINT64   Pml4Phys,
  IN BOOLEAN  Fresh
  )
{
  UINT8   *P = (UINT8 *)Page;
  UINT64  *Gdt;
  UINTN    TemplateSize;
  UINTN    Entry64Off;

  TemplateSize = (UINTN)S3WakeStubTemplateEnd - (UINTN)S3WakeStubTemplate;
  //
  // v52 (audit M-4): tie the C patch offsets to the generated layout.  The
  // linker/assembler already fails if the stub's code grows past a `. =`
  // pin (".org backwards"), but nothing checked that the C constants used to
  // patch the copied page (S3_WAKE_STACK_OFF / ENTRY / CTX) still describe
  // the template this build emitted.  If they drift, the stack-pointer patch
  // would overwrite stub code - on the S3 wake path, where the failure is an
  // unrecoverable resume hang with no serial output.  One boot-time check
  // against the assembler's own end marker makes the drift impossible.
  //
  if (TemplateSize != S3_WAKE_CTX_OFF + sizeof (UINT64)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 wake stub: template size 0x%lx does not match the C "
            "layout (ctx end 0x%lx) - refusing to build the wake page\n",
            (UINT64)TemplateSize,
            (UINT64)(S3_WAKE_CTX_OFF + sizeof (UINT64))));
    return;
  }
  STATIC_ASSERT (S3_WAKE_STACK_OFF + sizeof (UINT64) <= S3_WAKE_ENTRY_OFF,
                 "S3 wake stub stack field overlaps the entry pointer");
  STATIC_ASSERT (S3_WAKE_ENTRY_OFF + sizeof (UINT64) <= S3_WAKE_CTX_OFF,
                 "S3 wake stub entry field overlaps the context pointer");
  STATIC_ASSERT (S3_WAKE_CTX_OFF + sizeof (UINT64) <= S3_WAKE_STACK_TOP,
                 "S3 wake stub patched fields overlap the initial stack top");
  //
  // NOTE: the template is copied WHOLE, so its size legitimately exceeds
  // S3_WAKE_BLOCK_OFF - it carries the three 64-bit data fields the 64-bit
  // stage reads RIP-relative (stack top, C entry, context pointer) at
  // 0x2E0..0x2F8, and those must survive the copy.  The only real constraints
  // are that it fits in the page and that its *code* does not run into the
  // block; Entry64Off is far below S3_WAKE_BLOCK_OFF.
  //
  // An earlier version rejected any template larger than the block offset and
  // returned early - the page was then never built at all, the FACS woke into
  // uninitialised RAM and Bochs logged "write beyond limit" forever.
  //
  if (TemplateSize > S3_WAKE_PAGE_SIZE) {
    return;
  }

  if (Fresh) {
    ZeroMem (P, S3_WAKE_PAGE_SIZE);
    CopyMem (P, S3WakeStubTemplate, TemplateSize);
  } else {
    //
    // REBUILD IN PLACE AT AN S3 ENTRY: do NOT zero the page.  After a
    // wake-chain resume the BSP's ROOT STACK IS THIS PAGE'S STACK AREA: the
    // wake C stage enters the OS as a guest with a VMCB/VMCS whose host RSP is
    // the wake stack (0x9DEF0), so the guest's next SLP_EN exit runs the S3
    // entry - and S3WakeChainPublishEx - on that stack.  A ZeroMem here wiped
    // the running frames: measured on the AMD-V Linux rig arm (63c2199), the
    // publish returned to RIP=0x10217, third #GP, cold boot instead of cycle 2.
    // Only the stub code and far-pointer immediates (0x000..0x200) are copied;
    // the GDT/GDTR/IDTR/far/stack/PML4 fields are written below, the block is
    // rewritten by the caller, and the stack bytes are left untouched.
    //
    CopyMem (P, S3WakeStubTemplate, S3_WAKE_BLOCK_OFF);
  }

  Gdt = (UINT64 *)(P + S3_WAKE_GDT_OFF);
  Gdt[0] = 0;
  Gdt[1] = 0x00AF9B000000FFFFull;              // 0x08: 64-bit code, base 0, 4 GiB
  Gdt[2] = 0x00CF93000000FFFFull;              // 0x10: data RW, base 0, 4 GiB
  Gdt[3] = 0x00CF9B000000FFFFull;              // 0x18: 32-bit code (D=1, L=0)

  *(UINT16 *)(P + S3_WAKE_GDTR_OFF + 0) = 0x1F;                  // 4 descriptors
  *(UINT32 *)(P + S3_WAKE_GDTR_OFF + 2) = (UINT32)(Page + S3_WAKE_GDT_OFF);
  *(UINT16 *)(P + S3_WAKE_IDTR_OFF + 0) = 0xFFFF;                // base 0: any fault
  *(UINT32 *)(P + S3_WAKE_IDTR_OFF + 2) = 0;                     //   is a clean reset

  //
  // The 16-bit stage enters the 64-bit one with an IMMEDIATE far jump
  // (`66 EA <off32> <sel16>`) whose 4-byte offset is patched here - the proven
  // form the AP SIPI trampoline uses on this platform.  The indirect form
  // (`jmp far [mem]`) triple-faulted here (measured: the stub printed
  // M,G,4,P,E,C and reset at the jump).
  //
  Entry64Off = (UINTN)S3WakeStubEntry64 - (UINTN)S3WakeStubTemplate;
  *(UINT32 *)(P + ((UINTN)S3WakeStubFarOff - (UINTN)S3WakeStubTemplate)) =
    (UINT32)(Page + (UINTN)S3WakeStubEntry32 - (UINTN)S3WakeStubTemplate);
  *(UINT32 *)(P + ((UINTN)S3WakeStubFar64 - (UINTN)S3WakeStubTemplate)) =
    (UINT32)(Page + Entry64Off);

  *(UINT64 *)(P + S3_WAKE_STACK_OFF) = (UINT64)(Page + S3_WAKE_STACK_TOP - 0x10);
  *(UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_PML4) = Pml4Phys;
}

/**
  Build the isolated page tables the OS wake vector runs on while it is a
  virtual-8086 guest (design finding F6 / risk R4).

  N9 grants U/S=1 across 0-4 GiB so the firmware's own real-mode thunks can
  write their low-memory scratch from CPL 3 (see the note in
  VmxHostBuildIdentityPageTables).  The OS wake vector is NOT the firmware: it is
  a guest-supplied blob, and it has no business writing hypervisor memory.  This
  builds a private 32-bit PAE PDPT whose first 2 MiB stays user-accessible (the
  real-mode IVT/BDA/EBDA and the OS's own real-mode blob/stack all live there)
  and whose every other 2 MiB page is supervisor-only.

  It only narrows the guest's access while the guest runs on our tables: once the
  OS installs its own CR3 and runs at CPL 0 it can map anything, which no
  page-table trick can prevent on a platform without EPT.

  @retval TRUE  the wake guest has isolated page tables.
**/
/**
  v53 (audit F-08): is this physical address usable as the legacy-PAE CR3 of the
  S3 wake guest?  Legacy PAE (CR4.PAE=1, EFER.LME=0) takes a 32-bit CR3: the
  table must be 32-byte aligned (bits 31:5 are the address, bits 4:0 reserved)
  and every byte of it must be below 4 GiB.  Pure; pinned by the boot KAT.
**/
BOOLEAN
S3WakePdptUsable (
  IN UINT64  Phys
  )
{
  if ((Phys == 0) || ((Phys & 0x1F) != 0)) {
    return FALSE;
  }
  return (BOOLEAN)((Phys + 5 * SIZE_4KB) <= 0x100000000ull);
}

STATIC
BOOLEAN
S3WakeBuildGuestPageTables (
  VOID
  )
{
  UINT64                 *Pml4;
  UINT64                 *Pdpt;
  UINT64                 *WakePdpt;
  UINT64                 *WakePd[4];
  EFI_PHYSICAL_ADDRESS    Pages;
  UINTN                   i;
  UINTN                   j;

  if (gVmxHostBlock.Pml4Phys == 0) {
    return FALSE;
  }
  Pml4 = (UINT64 *)(UINTN)gVmxHostBlock.Pml4Phys;
  Pdpt = (UINT64 *)(UINTN)(Pml4[0] & ~(UINT64)0xFFF);
  if (Pdpt == NULL) {
    return FALSE;
  }

  //
  // One page for the PDPT and four for the page directories (0-4 GiB, 2 MiB
  // pages), reserved so the OS can never reclaim them.
  //
  // v53 (audit F-08): the wake guest runs with CR4.PAE=1 but EFER.LME=0, i.e.
  // LEGACY PAE, where CR3 is a 32-bit physical address in bits 31:5 (bits 4:0
  // reserved, bits 63:32 must be zero for VM entry).  AllocateMaxAddress keeps
  // the whole block below 4 GiB; AllocateAnyPages could hand back a page above
  // it and VM entry would fail during the wake.  The 32-byte alignment the
  // architecture requires for a PAE CR3 is implied by the 4 KiB page alignment
  // and checked explicitly below.
  //
  Pages = 0xFFFFFFFFull;
  if (EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType,
                                     5, &Pages))) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 wake: isolated wake-guest page tables not allocated - "
            "the OS wake vector will run on the N9 identity map\n"));
    return FALSE;
  }
  if (!S3WakePdptUsable (Pages)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 wake: wake-guest PDPT at 0x%lx is not a usable legacy "
            "PAE CR3 (must be 32-byte aligned and below 4 GiB) - the OS wake "
            "vector will run on the N9 identity map\n",
            (UINT64)Pages));
    return FALSE;
  }
  WakePdpt = (UINT64 *)(UINTN)Pages;
  for (i = 0; i < 4; i++) {
    WakePd[i] = (UINT64 *)(UINTN)(Pages + (i + 1) * SIZE_4KB);
  }
  ZeroMem (WakePdpt, SIZE_4KB);
  for (i = 0; i < 4; i++) {
    UINT64  *SrcPd = (UINT64 *)(UINTN)(Pdpt[i] & ~(UINT64)0xFFF);

    CopyMem (WakePd[i], SrcPd, SIZE_4KB);
    for (j = 0; j < 512; j++) {
      //
      // Supervisor-only, except the first 2 MiB: the VM86 guest must be able to
      // write the IVT/BDA/EBDA and its own real-mode code and stack there.
      //
      if ((i != 0) || (j != 0)) {
        WakePd[i][j] &= ~(UINT64)BIT2;
      }
    }
    WakePdpt[i] = ((UINT64)(UINTN)WakePd[i]) | BIT0;    // present only: PAE PDPTEs
  }

  mS3WakePdpt32 = (UINTN)Pages;
  return TRUE;
}

/**
  The identity PML4 of the backend that owns this boot: the VT-x host map, or
  the AMD-V host map when that backend's launch is armed.  The two backends
  build their own; the wake stub must switch to the right one, and "is any
  identity map present" must not be answered with the VT-x one alone.
**/
STATIC
UINT64
S3Pml4ForActiveBackend (
  VOID
  )
{
  if (S3SvmLaunchArmed ()) {
    return S3SvmIdentityPml4 ();
  }
  return gVmxHostBlock.Pml4Phys;
}

/**
  Allocate and build the < 1 MiB wake page.  Called at driver entry, only when
  the firmware has NO PI S3 stack (the wake chain is the only resume route).

  @retval EFI_SUCCESS  the page exists; the block is filled at the trap.
**/
STATIC
EFI_STATUS
S3WakeChainAllocate (
  VOID
  )
{
  EFI_PHYSICAL_ADDRESS  LowPage;
  EFI_STATUS            Status;
  UINTN                 Page;

  if (S3Pml4ForActiveBackend () == 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 wake: no identity page tables yet (backend PML4=0) - "
            "wake chain NOT armed\n"));
    return EFI_NOT_READY;
  }

  LowPage = 0xFFFFF;
  Status  = gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType, 1, &LowPage);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 wake: no free page below 1 MiB (%r) - wake chain NOT "
            "armed, S3 stays refused\n", Status));
    return Status;
  }
  Page = (UINTN)LowPage;
  if ((Page + S3_WAKE_PAGE_SIZE) > 0x100000 ||
      (Page & 0xFFF) != 0 ||
      (VmxHostVaToPa ((VOID *)Page) != (UINT64)Page)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 wake: page 0x%lx unusable (must be < 1 MiB, 4 KiB "
            "aligned and identity mapped, phys 0x%lx)\n",
            (UINT64)Page, VmxHostVaToPa ((VOID *)Page)));
    return EFI_DEVICE_ERROR;
  }

  S3WakeBuildPage (Page, gVmxHostBlock.Pml4Phys, TRUE);
  mS3WakePage = Page;

  if (!S3WakeBuildGuestPageTables ()) {
    mS3WakePdpt32 = 0;
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 wake: page 0x%lx (stub 0x%lx, block 0x%lx, gdt 0x%lx), "
          "identity PML4 0x%lx, wake-guest PDPT 0x%lx\n",
          (UINT64)Page, (UINT64)Page,
          (UINT64)(Page + S3_WAKE_BLOCK_OFF), (UINT64)(Page + S3_WAKE_GDT_OFF),
          gVmxHostBlock.Pml4Phys, (UINT64)mS3WakePdpt32));
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] S3 wake: page 0x%lx ALLOCATED (sub-1-MiB window ok, identity mapped) - the Gfx thunk shrink to 2 pages left room for it\n",
          (UINT64)Page));
  return EFI_SUCCESS;
}

/**
  Push the S3-arming fields into the RELOCATED IMAGE COPY's context array.

  VmxHostSyncState() copies the WHOLE per-CPU context and is only safe before a
  vCPU is running: after an AP has VMLAUNCHed, its live state (WaitForSipi,
  SipiPark, ApState, SelfStartPhase, the VM86/shadow fields, the HLT park
  watcher ...) is owned by the copy, because every VM exit after the launch runs
  from the relocated image.  Copying the original image's snapshot over it
  silently rewinds that state machine - the class of bug the HandleSipi
  activity-state fallback was papering over.

  So S3ResumeArm (and S3ResumePrepare for the plan fields) publishes exactly
  the fields it owns, on every CPU:
    * the S3 arming flags and wake-chain addresses the S3-entry path reads;
    * the APIC ids (the S3-entry park loop targets INIT/SIPI with them);
    * the park slot/VMCS addresses S3BuildParkSlots produced (the AP's own
      HandleInit reads ParkRequested/ParkFlagAddr from the copy).
  Nothing else is touched.

  Idempotent and safe pre-relocation (the copy is the same array then).
**/
STATIC
VOID
S3PublishArmState (
  VOID
  )
{
  VMX_CPU_CONTEXT  *Copy;
  UINTN             i;

  Copy = (VMX_CPU_CONTEXT *)VmxHostCopyOf ((VOID *)gVmxContext);
  if (Copy == (VMX_CPU_CONTEXT *)gVmxContext) {
    return;                                     // pre-relocation: one instance
  }
  for (i = 0; i < SSE42HV_MAX_VCPU; i++) {
    Copy[i].S3WakeChain      = gVmxContext[i].S3WakeChain;
    Copy[i].S3WakePagePhys   = gVmxContext[i].S3WakePagePhys;
    Copy[i].S3WakePml4Phys   = gVmxContext[i].S3WakePml4Phys;
    Copy[i].S3WakePdpt32Phys = gVmxContext[i].S3WakePdpt32Phys;
    Copy[i].S3FacsPhys       = gVmxContext[i].S3FacsPhys;
    Copy[i].S3FacsLength     = gVmxContext[i].S3FacsLength;
    Copy[i].S3FacsVersion    = gVmxContext[i].S3FacsVersion;
    Copy[i].S3Armed          = gVmxContext[i].S3Armed;
    Copy[i].S3NumCpus        = gVmxContext[i].S3NumCpus;
    Copy[i].Present          = gVmxContext[i].Present;
    Copy[i].ApicId           = gVmxContext[i].ApicId;
    Copy[i].ParkVmcsPhys     = gVmxContext[i].ParkVmcsPhys;
    Copy[i].ParkSlotAddr     = gVmxContext[i].ParkSlotAddr;
    Copy[i].ParkFlagAddr     = gVmxContext[i].ParkFlagAddr;
  }
}

/**
  ReadyToBoot: cache the FACS address/length/version (no gST at the trap) and
  decide whether the wake chain can be serviced at all.

  If the FACS cannot be found, or it advertises no 32-bit firmware waking vector
  field, the chain is DISARMED here: S3Armed goes FALSE, so Sse42HvAcpiApplyS3
  Policy (called right after this) removes \_S3 again and an S3-typed write is
  refused exactly as in the unarmed configuration.  That is finding F5 (there is
  nothing to chain to) and design section 6.3 item 2 (refuse rather than chain to
  something we cannot service).
**/
VOID
S3WakeChainPrepare (
  VOID
  )
{
  UINT8   *Fadt;
  UINT64   Facs = 0;
  UINT32   Length = 0;
  UINT8    Version = 0;
  UINTN    i;

  if (!gVmxContext[0].S3WakeChain) {
    return;
  }
  if (gVmxContext[0].S3FacsPhys != 0) {
    return;                                     // already cached (idempotent)
  }
  mS3WakePrepareCalls++;

  Fadt = S3FindFadt ();
  if (Fadt == NULL) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 wake: FADT not found (call %lu)\n", (UINT64)mS3WakePrepareCalls));
    goto NotFound;
  }
  //
  // X_FIRMWARE_CTRL (FADT offset 0x84) only exists in an ACPI 2.0+ FADT: the
  // ACPI 1.0 table ends at 0x74.  An unguarded read past the end of a short
  // FADT consumes whatever follows it in memory, and a garbage non-zero value
  // there is taken as a real FACS pointer - which can disarm the wake chain
  // (or arm it onto random memory) on firmware that is perfectly serviceable
  // through the legacy FIRMWARE_CTRL field.  Gate on the table's own length.
  //
  if (*(UINT32 *)(UINTN)(Fadt + 4) >= 0x88) {
    Facs = *(UINT64 *)(UINTN)(Fadt + 0x84);          // X_FIRMWARE_CTRL
  }
  if (Facs == 0) {
    Facs = *(UINT32 *)(UINTN)(Fadt + 0x24);          // FIRMWARE_CTRL
  }
  if (Facs == 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 wake: FADT 0x%lx has no FACS pointer (call %lu)\n",
            (UINT64)(UINTN)Fadt, (UINT64)mS3WakePrepareCalls));
    goto NotFound;
  }
  Length  = *(UINT32 *)(UINTN)(Facs + 0x04);
  Version = *(UINT8 *)(UINTN)(Facs + 0x20);
  if (Length < 0x0C + 4) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 wake: FACS 0x%lx length 0x%x is too short for the "
            "32-bit waking vector\n", Facs, Length));
    goto NotFound;
  }

  for (i = 0; i < SSE42HV_MAX_VCPU; i++) {
    gVmxContext[i].S3FacsPhys    = Facs;
    gVmxContext[i].S3FacsLength  = Length;
    gVmxContext[i].S3FacsVersion = Version;
  }
  S3PublishArmState ();
  //
  // The AMD-V exit path runs from a relocated copy made before this point, so
  // the cached FACS must be republished into it.  A no-op on VT-x.
  //
  S3SvmSyncArmState ();

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 wake: FACS=0x%lx len=0x%x ver=%u (wake vector field %a), "
          "wake page=0x%lx, stub entry=0x%lx\n",
          Facs, Length, (UINT32)Version,
          (Length > 32) ? "present (32+64-bit)" : "32-bit only",
          gVmxContext[0].S3WakePagePhys, gVmxContext[0].S3WakePagePhys));
  return;

NotFound:
  //
  // First attempt (driver entry) only reports: the FACS may still appear before
  // the OS is handed the tables.  The ReadyToBoot attempt is final - without a
  // FACS there is nothing to chain to (finding F5), so S3 itself is disarmed
  // again and Sse42HvAcpiApplyS3Policy (called right after) removes \_S3.
  //
  if (mS3WakePrepareCalls < 2) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3 wake: no usable FACS yet - will retry at ReadyToBoot\n"));
    S3SvmSyncArmState ();
    return;
  }
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] S3 wake: no usable FACS at ReadyToBoot - disarming the wake "
          "chain and S3 itself (nothing to chain to)\n"));
  for (i = 0; i < SSE42HV_MAX_VCPU; i++) {
    gVmxContext[i].S3WakeChain = FALSE;
    gVmxContext[i].S3Armed     = FALSE;
  }
  S3PublishArmState ();
  S3SvmSyncArmState ();
}

/**
  Capture this boot's S3 arm state.

  The AMD-V backend makes its relocated image copy at driver entry and this
  file's S3 arming runs after that, so the copy's copy of the state starts
  zeroed.  S3SvmSyncArmState() calls this and publishes the whole struct with
  one SvmHostSyncScalar(), which is why the state is a plain-data struct.
**/
VOID
S3GetArmState (
  OUT S3_ARM_STATE  *State
  )
{
  VMX_CPU_CONTEXT  *Ctx = &gVmxContext[0];

  ZeroMem (State, sizeof (*State));
  //
  // Read the wake page/PML4 from the per-CPU CONTEXT, not from this file's
  // statics.  The SLP_EN trap runs from the RELOCATED IMAGE COPY, where the
  // file-scope mS3WakePage is still zero (nothing publishes a static into the
  // copy); only the context array is published.  Measured on the VT-x legacy
  // wake chain: the trap classified the write as armed chain=1 with
  // facs=0x3FBFB000 but reported "no FACS ... or no wake page (0x0)" and
  // refused the sleep.  The original image (arming time) has the context
  // fields set by S3ResumePrepare, so the fallback is only for a caller that
  // runs before that.
  //
  State->WakePagePa    = (Ctx->S3WakePagePhys != 0)
                           ? (UINT64)Ctx->S3WakePagePhys : (UINT64)mS3WakePage;
  State->Pml4Pa        = (Ctx->S3WakePml4Phys != 0)
                           ? (UINT64)Ctx->S3WakePml4Phys
                           : gVmxHostBlock.Pml4Phys;
  State->FacsPa        = Ctx->S3FacsPhys;
  State->FacsLength    = Ctx->S3FacsLength;
  State->FacsVersion   = (UINT32)Ctx->S3FacsVersion;
  State->NumCpus       = Ctx->S3NumCpus;
  State->WakeChain     = Ctx->S3WakeChain ? 1u : 0u;
  State->Armed         = Ctx->S3Armed ? 1u : 0u;
  State->S3Found       = Ctx->S3Found ? 1u : 0u;
  State->S3SlpTypValid = Ctx->S3SlpTypValid ? 1u : 0u;
  State->S3SlpTyp      = (UINT32)Ctx->S3SlpTyp;
  State->S5SlpTypValid = Ctx->S5SlpTypValid ? 1u : 0u;
  State->S5SlpTyp      = (UINT32)Ctx->S5SlpTyp;
  State->SleepTrusted  = Ctx->SleepTrusted ? 1u : 0u;
  State->Pm1aPort      = (UINT32)Sse42HvAcpiResolveSleepPort (Ctx->Pm1aCntPort);
  State->Pm1bPort      = (UINT32)Ctx->Pm1bCntPort;
}

/**
  Record a permanent fail-closed marker in the wake block and print it.

  Shared by the VT-x and AMD-V resume paths: the block is the only channel that
  survives the reset, so a failed re-arm leaves "S3RF"|step|detail there for
  the next boot (or a debugger) to read.
**/
VOID
S3WakeBlockMarkFailure (
  IN UINTN   WakePage,
  IN UINT32  Step,
  IN UINT64  Detail
  )
{
  if ((WakePage == 0) || ((WakePage & 0xFFF) != 0)) {
    return;
  }
  *(volatile UINT64 *)(UINTN)(WakePage + S3_WAKE_BLOCK_OFF + S3_WB_REARM_FAIL) =
    S3_REARM_FAIL_MAGIC | ((UINT64)(Step & 0xFFFF) << 16) | (Detail & 0xFFFF);
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] S3-REARM-FAIL step=%u detail=0x%lx - marker in the S3 wake "
          "block at +0x%x; halting (fail closed)\n",
          Step, Detail, S3_WAKE_BLOCK_OFF + S3_WB_REARM_FAIL));
}

/**
  Classify one PM1_CNT write against the arm state.  One implementation for
  both backends; the AMD-V device code calls this instead of duplicating the
  classifier's inputs (the exact bug class that made an S3-typed write reach
  the chipset in v42).
**/
UINT32
S3ClassifySleepWrite (
  IN UINT16               Value16,
  IN CONST S3_ARM_STATE  *State
  )
{
  STATIC_ASSERT (S3_SLEEP_NONE   == SSE42HV_SLEEP_NONE,   "sleep class NONE");
  STATIC_ASSERT (S3_SLEEP_S3     == SSE42HV_SLEEP_S3,     "sleep class S3");
  STATIC_ASSERT (S3_SLEEP_S5     == SSE42HV_SLEEP_S5,     "sleep class S5");
  STATIC_ASSERT (S3_SLEEP_REFUSE == SSE42HV_SLEEP_REFUSE, "sleep class REFUSE");

  return Sse42HvAcpiClassifySleepWrite (
           Value16,
           (BOOLEAN)(State->Armed != 0),
           (BOOLEAN)(State->S3Found != 0),
           (BOOLEAN)(State->S3SlpTypValid != 0),
           (UINT8)State->S3SlpTyp,
           (BOOLEAN)(State->S5SlpTypValid != 0),
           (UINT8)State->S5SlpTyp,
           (BOOLEAN)(State->SleepTrusted != 0)
           );
}

/**
  Apply the ACPI S3 policy from the final armed state.  The VT-x launch path
  does this inline after VMLAUNCH; the AMD-V launch path returns from
  Sse42HvDeferredLaunch before that code, so it calls this instead.  Keeping
  one implementation means the two backends cannot offer different ACPI
  contracts.
**/
VOID
S3ApplyAcpiPolicy (
  IN BOOLEAN  Armed
  )
{
  Sse42HvAcpiApplyS3Policy (Armed);

  DEBUG ((Armed ? DEBUG_INFO : DEBUG_ERROR,
          "[Sse42Hv] S3 policy applied from the FINAL armed state: %a\n",
          Armed ? "ARMED (\\_S3 kept, PM1_CNT trapped, resume re-arms the "
                  "hypervisor)"
                : "DISARMED (\\_S3 removed, S3-typed SLP_EN writes dropped)"));

  if (!Armed && !Sse42HvAcpiSleepStateTrusted ()) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] FAIL-CLOSED: S3 is disarmed AND the ACPI sleep state is "
            "NOT TRUSTED - the guest could still reach a sleep state this "
            "hypervisor cannot survive; halting\n"));
    Sse42HvPanicFatalBoot (Sse42HvPanicPathAcpiFailClose, 0xE5, 0);
  }
}

/**
  The trap side, shared by both backends: read the guest's own FACS waking
  vectors, stash BOTH, publish our stub as the 32-bit real-mode waking vector
  (FACS+0x0C) and zero the 64-bit X vector (FACS+0x18) so the firmware uses the
  real-mode transfer the stub is built for, fill the wake block and flush the
  caches.

  The X_FWV zeroing is load-bearing, not cosmetic: ACPI 2.0+ firmware (OVMF's
  S3Resume2Pei / BootScriptExecutorDxe) treats a non-zero
  X_FIRMWARE_WAKING_VECTOR as "enter in 32-bit protected mode, page disabled"
  (AsmDisablePaging64 with CS=0x10), and this stub is 16-bit real-mode code.
  See the publish site below for the measured failure.

  THE DECISION THAT MATTERS: the #VMEXIT IS NOT RESUMED.
  =======================================================
  S3 is a package reset.  On the way down the platform has already been told
  to power down; on the way up it restarts the BSP at the FACS waking vector
  (real mode, CS = vector >> 4, IP = vector & 0xF), exactly like a cold reset
  except that DRAM - and therefore our block, the stub, the relocated image and
  the guest's saved image - survives.  There is no architectural event that
  returns control to the instruction after the OUT: EFER.SVME, VM_CR,
  VM_HSAVE_PA, the debug registers, the LAPIC and the host GDTR/IDTR are all
  reset on the VT-x side and on the AMD-V side alike.  So the only correct
  behaviour here is:
    * publish the stub as the platform's waking vector,
    * let the real OUT reach the chipset (the caller does it after TRUE),
    * never advance the guest's RIP and never "return" from this exit.
  A caller that resumed the exit would be emulating a return that the platform
  never produces.  The refusal contract is the other half: when nothing
  serviceable can be published, this returns FALSE and the caller DROPS the
  write (the guest keeps running under the hypervisor) instead of sleeping
  into a vector we cannot service.

  @param[in] State     Arm state (must name a wake page and a FACS).
  @param[in] Backend   S3_WAKE_BACKEND_VMX or S3_WAKE_BACKEND_SVM.
  @param[in] Pml4Pa    Identity PML4 the 16-bit stage loads.
  @param[in] Cr0       CR0 the 16-bit stage loads.
  @param[in] Cr4       CR4 the 16-bit stage loads.
  @param[in] CEntryPa  Relocated-copy address of S3WakeChainEntry.

  @retval TRUE   published; the caller must now execute the real OUT.
  @retval FALSE  nothing published; the caller must NOT sleep.
**/
BOOLEAN
S3WakeChainPublishEx (
  IN CONST S3_ARM_STATE  *State,
  IN UINT32               Backend,
  IN UINT64               Pml4Pa,
  IN UINT64               Cr0,
  IN UINT64               Cr4,
  IN UINTN                CEntryPa
  )
{
  volatile UINT8  *Facs;
  UINT8           *P;
  UINT32           OsVector;
  UINT64           OsVector64;
  BOOLEAN          HasX;
  UINTN            i;
  UINTN            Far64Off;

  if ((State->WakePagePa == 0) || (State->FacsPa == 0)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 wake: no FACS (0x%lx) or no wake page (0x%lx) at the "
            "SLP_EN trap - refusing the S3 write\n",
            (UINT64)State->FacsPa, (UINT64)State->WakePagePa));
    return FALSE;
  }
  if ((State->WakePagePa & 0xFFF) != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 wake: wake page 0x%lx is not 4 KiB aligned - refusing "
            "the S3 write\n", (UINT64)State->WakePagePa));
    return FALSE;
  }
  Facs = (volatile UINT8 *)(UINTN)State->FacsPa;
  //
  // The guest's own vectors, read BEFORE the patch.  The 64-bit field exists
  // only when the FACS advertises it (ACPI 2.0+ length/version); an unguarded
  // read past an ACPI 1.0 FACS would consume the next object in memory and
  // "stash" garbage as the guest's vector.
  //
  OsVector = *(volatile UINT32 *)(UINTN)(Facs + 0x0C);       // FIRMWARE_WAKING_VECTOR
  HasX     = (BOOLEAN)((State->FacsLength > 32) && (State->FacsVersion >= 1));
  OsVector64 = 0;
  if (HasX) {
    OsVector64 = *(volatile UINT64 *)(UINTN)(Facs + 0x18);   // X_FIRMWARE_WAKING_VECTOR
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 wake: FACS=0x%lx len=0x%x ver=%u guest FWV=0x%x "
          "X_FWV=0x%lx page=0x%lx backend=%u\n",
          (UINT64)State->FacsPa, (UINT32)State->FacsLength,
          (UINT32)State->FacsVersion, OsVector, OsVector64,
          (UINT64)State->WakePagePa, Backend));

  //
  // Refusal rules (design section 6.3): only a real-mode entry we can actually
  // virtualise is serviceable.  A 64-bit-only vector, an absent vector, or a
  // vector at or above 1 MiB gets the S3 write DROPPED, which is exactly what
  // the unarmed path does: the machine keeps running under the hypervisor and
  // the FACS is left untouched.
  //
  if (OsVector == 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 wake: the guest published NO 32-bit wake vector "
            "(X_FWV=0x%lx) - refusing the S3 write (F5: nothing to chain to)\n",
            OsVector64));
    return FALSE;
  }
  if (OsVector >= 0x100000) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 wake: guest wake vector 0x%x is not a real-mode entry "
            "(>= 1 MiB) - refusing the S3 write\n", OsVector));
    return FALSE;
  }
  //
  // The 64-bit field is a linear address; a non-zero value we cannot enter is
  // named rather than silently ignored.  A guest that published only the
  // 64-bit form is unserviceable and was refused above.
  //
  if (HasX && (OsVector64 != 0) && (OsVector64 >= 0x100000)) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3 wake: guest X_FWV=0x%lx is not a real-mode entry - it "
            "is stashed and overwritten; the 32-bit vector 0x%x is the entry the "
            "stub will re-enter\n", OsVector64, OsVector));
  }

  //
  // REBUILD THE STUB PAGE AT EVERY S3 ENTRY.  The page is reserved memory below
  // 1 MiB, but the OS that runs between two resumes is free to write into it:
  // the flat WinPE AMD-V 3-cycle arm (4c69d9f) read the GDT copy back as
  // gdt2 = 0xBEB1A0B7 (a page-table-like value) at cycle 2 instead of the data
  // descriptor, and the wake stub's 16->32-bit far jump through selector 0x18
  // then faulted ("gate type 0 unsupported in long mode"); the stub's IDT is
  // base 0 by design, so the fault became a triple fault and a cold boot
  // instead of a resume.  The stub code, far-pointer immediates, GDT, GDTR and
  // IDTR are therefore refilled from the template here (Fresh=FALSE: in place,
  // without zeroing - after a wake-chain resume this page's stack area IS the
  // BSP's running root stack, see S3WakeBuildPage); the block and the FACS
  // fields are rewritten below, as before.
  //
  S3WakeBuildPage ((UINTN)State->WakePagePa, Pml4Pa, FALSE);
  P = (UINT8 *)(UINTN)State->WakePagePa;
  *(UINT32 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_MAGIC_LO) = S3_WB_MAGIC_LO_VAL;
  *(UINT32 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_MAGIC_HI) = S3_WB_MAGIC_HI_VAL;
  *(UINT32 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_OSVECTOR) = OsVector;
  *(UINT32 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_OSVEC64)  = (UINT32)OsVector64;
  *(UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_OSVEC32_RAW) = (UINT64)OsVector;
  *(UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_OSVEC64_RAW) = OsVector64;
  *(UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_PAGE)     = (UINT64)State->WakePagePa;
  *(UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_PDPT32)   = 0;   // VT-x fills below
  *(UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_VMXON)    = 0;
  *(UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_VMCS)     = 0;
  *(UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_FACS)     = (UINT64)State->FacsPa;
  *(UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_CENTRY)   = (UINT64)CEntryPa;
  *(UINT32 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_CPUCOUNT) = State->NumCpus;
  *(UINT32 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_BACKEND)  = Backend;
  *(UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_REARM_FAIL) = 0;
  *(UINT64 *)(P + S3_WAKE_STACK_OFF) = (UINT64)(State->WakePagePa +
                                                 S3_WAKE_STACK_TOP - 0x10);
  *(UINT64 *)(P + S3_WAKE_ENTRY_OFF) = (UINT64)CEntryPa;
  *(UINT64 *)(P + S3_WAKE_CTX_OFF)   = (UINT64)State->WakePagePa;
  *(UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_PML4) = Pml4Pa;
  *(UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_CR0)  = Cr0;
  *(UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_CR4)  = Cr4;

  //
  // The VT-x-specific block fields (the VMXON/VMCS regions and the isolated
  // 32-bit PAE PDPT the VM86 wake guest runs on).  Kept out of the shared
  // struct: the AMD-V stub never reads them, and the VT-x wrapper below fills
  // them from the BSP's context exactly as before.
  //
  if (Backend == S3_WAKE_BACKEND_VMX) {
    VMX_CPU_CONTEXT  *Ctx = &gVmxContext[0];
    *(UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_PDPT32) =
      (Ctx->S3WakePdpt32Phys != 0) ? Ctx->S3WakePdpt32Phys : gVmxHostBlock.Pdpt32Phys;
    *(UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_VMXON)  = Ctx->VmxonRegionPhys;
    *(UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_VMCS)   = Ctx->VmcsPhys;
  }

  //
  // Publish the stub as the ACPI **real-mode** waking vector only:
  // FIRMWARE_WAKING_VECTOR (FACS+0x0C) = the 16-bit stage, and
  // X_FIRMWARE_WAKING_VECTOR (FACS+0x18) = 0.
  //
  // The stub is 16-bit real-mode code (it enters `cli; cld; movw %cs,%ax; ...`
  // and builds the GDT/paging itself), so the platform must transfer to it in
  // real mode.  A non-zero X_FIRMWARE_WAKING_VECTOR selects the ACPI 2.0+
  // protected-mode transfer instead: OVMF's S3Resume2Pei and
  // BootScriptExecutorDxe both branch on `Facs->XFirmwareWakingVector != 0` ->
  // AsmDisablePaging64 (CS=0x10, PE=1, paging off) -> the stub is entered in
  // 32-bit protected mode.  Its first `movw %cs,%ax; movw %ax,%ds/%es/%ss` then
  // copies selector 0x10 (the firmware's 32-bit CODE selector) into SS; DS/ES
  // accept a readable code selector, SS does not, so the SS load #GPs.  The
  // stub's IDT is not loaded yet (that happens after `movw %ax,%ss`), so the
  // firmware's #GP gate is delivered through a descriptor that is not valid in
  // this mode and the machine loops on vector 0x0d.  Measured on the flat
  // WinPE AMD-V wake chain: the only COM1 output after the OVMF message
  // `Transfer to 32bit OS waking vector - 9D000` is nothing (no 'A' breadcrumb),
  // and Bochs logs `load_seg_reg(SS): not writable data segment` followed by
  // the `vector=0x0d` delivery loop - the stub died at its first SS load, before
  // it could touch its GDT or the far jump.
  //
  // Zeroing X_FWV makes an ACPI-conformant firmware fall back to the 16-bit
  // path: OVMF calls AsmTransferControl(FirmwareWakingVector), which enters in
  // real mode at CS = FWV>>4 : FWV&0xF - the same entry the platform reset and
  // the Bochs direct S3 wake vector give the stub, and the mode the Linux AMD-V
  // rig has always used (it bypasses the FACS via its private port channel).
  // Leaving the guest's X_FWV in place would be worse: the firmware would
  // transfer to the guest's own vector and never run the stub, so the
  // hypervisor would not be re-armed.  The guest's original X_FWV is stashed in
  // the wake block (S3_WB_OSVEC64_RAW), and the C stage still re-enters the
  // guest at the stashed 32-bit FIRMWARE_WAKING_VECTOR, so nothing about the
  // guest's wake path changes.
  //
  *(volatile UINT32 *)(UINTN)(Facs + 0x0C) = (UINT32)State->WakePagePa;
  if (HasX) {
    *(volatile UINT64 *)(UINTN)(Facs + 0x18) = 0;
  }

  //
  // Rig scaffolding: this emulator's S3 wake reads the vector from a private
  // port block (0x4FA..0x4FD, LSB first), NOT from the FACS - see
  // docs/S3_WAKE_CHAIN_DESIGN.md 3.5 and Bochs iodev/keyboard.cc.  Gated by
  // PcdSse42HvS3WakeChainPorts (default FALSE; only the S3 rig build sets it).
  // A real platform relies on the FACS alone, and this hook cannot disable S3:
  // it only ADDS the emulator channel.
  //
  if (FeaturePcdGet (PcdSse42HvS3WakeChainPorts)) {
    for (i = 0; i < 4; i++) {
      IoWrite8 ((UINT16)(0x4FA + i), (UINT8)(State->WakePagePa >> (i * 8)));
    }
  }

  //
  // The stub and the block must be in RAM before the platform resets.  ACPI
  // tells OSPM to flush caches before SLP_EN for exactly this reason.
  //
  AsmWbinvd ();

  //
  // DIAGNOSTIC: read the block back from root mode.  The next consumer is real
  // mode after a platform reset, where nothing can be inspected without a
  // debugger, so every value the stub depends on is logged here instead.
  //
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 wake: block magic=0x%x 0x%x vec=0x%x entry=0x%lx "
          "stack=0x%lx\n",
          *(volatile UINT32 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_MAGIC_LO),
          *(volatile UINT32 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_MAGIC_HI),
          *(volatile UINT32 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_OSVECTOR),
          *(volatile UINT64 *)(P + S3_WAKE_ENTRY_OFF),
          *(volatile UINT64 *)(P + S3_WAKE_STACK_OFF)));
  //
  // Print the far pointer the stub will actually execute, not the obsolete
  // indirect far-pointer block field: the transition is an IMMEDIATE
  // `66 EA <off32> <sel16>` at S3WakeStubFar64, patched by S3WakeBuildPage.
  //
  Far64Off = (UINTN)S3WakeStubFar64 - (UINTN)S3WakeStubTemplate;
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 wake: stub far=0x%x:0x%x gdtr=0x%lx/0x%x gdt1=0x%lx "
          "gdt2=0x%lx cr0=0x%lx cr4=0x%lx\n",
          (UINT32)*(volatile UINT16 *)(P + Far64Off + 4),
          *(volatile UINT32 *)(P + Far64Off),
          (UINT64)*(volatile UINT32 *)(P + S3_WAKE_GDTR_OFF + 2),
          (UINT32)*(volatile UINT16 *)(P + S3_WAKE_GDTR_OFF),
          *(volatile UINT64 *)(P + S3_WAKE_GDT_OFF + 8),
          *(volatile UINT64 *)(P + S3_WAKE_GDT_OFF + 16),
          *(volatile UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_CR0),
          *(volatile UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_CR4)));
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 wake: published stub 0x%lx - guest FWV 0x%x stashed "
          "(block+0x%x), X_FWV 0x%lx stashed (block+0x%x); FACS+0x0C=0x%x%s "
          "FACS+0x18=0x%lx (X_FWV zeroed: real-mode transfer only).  The "
          "SLP_EN exit is NOT resumed: the platform restarts at the stub.\n",
          (UINT64)State->WakePagePa, OsVector,
          (UINT32)S3_WB_OSVEC32_RAW, OsVector64, (UINT32)S3_WB_OSVEC64_RAW,
          *(volatile UINT32 *)(UINTN)(Facs + 0x0C),
          FeaturePcdGet (PcdSse42HvS3WakeChainPorts) ? ", ports 0x4FA..0x4FD written" : "",
          HasX ? *(volatile UINT64 *)(UINTN)(Facs + 0x18) : (UINT64)0));
  return TRUE;
}

/**
  The VT-x wrapper: fill the arm state from the BSP context and the VMX
  capability MSRs, then run the shared hook.

  @retval TRUE   published - the caller executes the real OUT and never resumes.
  @retval FALSE  unserviceable - the caller drops the write and resumes.
**/
STATIC
BOOLEAN
S3WakeChainPublish (
  VOID
  )
{
  S3_ARM_STATE  State;
  UINT64        Cr0Fixed0;
  UINT64        Cr0Fixed1;
  UINT64        Cr4Fixed0;
  UINT64        Cr4Fixed1;
  UINT64        Cr0;
  UINT64        Cr4;

  S3GetArmState (&State);

  //
  // The CR0/CR4 the 16-bit stage loads.  The CPU is at its reset state, so both
  // are built from the VMX capability MSRs (FIXED0 gives the bits that must be
  // 1 - PE/PG on a part without Unrestricted Guest - and FIXED1 the bits that
  // may be 1).  CR4 keeps PAE for the 4-level identity map; VMXE is set later,
  // by the 64-bit stage, right before VMXON.
  //
  Cr0Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED0);
  Cr0Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED1);
  Cr4Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED0);
  Cr4Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED1);
  Cr0 = (Cr0Fixed0 | CR0_PE | CR0_PG | BIT5 /*NE*/ | BIT4 /*ET*/ |
         BIT30 /*CD*/ | BIT29 /*NW*/) & Cr0Fixed1;
  //
  // CR4.VMXE is deliberately EXCLUDED here even though IA32_VMX_CR4_FIXED0
  // contains it (0x2000 on this CPU model).  The S3 reset also cleared
  // IA32_FEATURE_CONTROL, and setting CR4.VMXE while VMX is locked off is a
  // #GP - which in real mode is a triple fault and a reset loop.  The 64-bit
  // stage locks IA32_FEATURE_CONTROL first and only then sets CR4.VMXE, the
  // same order S3VmxReArm uses.
  //
  // CR4.OSFXSR / OSXMMEXCPT are included: the 64-bit stage is compiled C and
  // the VM-exit trampoline spills XMM0..XMM15 with MOVDQU, both of which are
  // #UD without OSFXSR.
  //
  Cr4 = ((Cr4Fixed0 & ~(UINT64)CR4_VMXE) | BIT5 /*PAE*/ |
         CR4_OSFXSR | BIT10 /*OSXMMEXCPT*/) & Cr4Fixed1;

  return S3WakeChainPublishEx (
           &State,
           S3_WAKE_BACKEND_VMX,
           State.Pml4Pa,
           Cr0,
           Cr4,
           (UINTN)VmxHostCopyOf ((VOID *)S3WakeChainEntry)
           );
}

/**
  CR0 the AP park stub loads, from the CPU's own VMX capability MSRs.
**/
STATIC
UINT32
S3ParkSlotCr0 (
  IN UINT64  Cr0Fixed0,
  IN UINT64  Cr0Fixed1
  )
{
  return (UINT32)((Cr0Fixed0 | CR0_PE | CR0_PG | BIT5 /*NE*/ | BIT4 /*ET*/ |
                   BIT30 /*CD*/ | BIT29 /*NW*/) & Cr0Fixed1);
}

/**
  CR4 the AP park stub loads, from the CPU's own VMX capability MSRs.

  CR4.VMXE MUST stay set: the whole point of the stub is to reach VMXON, and
  VMXON with CR4.VMXE = 0 raises #UD/#GP.  The old expression explicitly ANDed
  it out, so even a correctly laid-out stub could never bring the AP under VMX -
  measured: the AP took #GP at the `vmxon 0x80` instruction with CR4 = 0x620
  (PAE|OSFXSR|OSXMMEXCPT, no VMXE) and triple-faulted the box.
**/
STATIC
UINT32
S3ParkSlotCr4 (
  IN UINT64  Cr4Fixed0,
  IN UINT64  Cr4Fixed1
  )
{
  return (UINT32)((Cr4Fixed0 | CR4_VMXE | BIT5 /*PAE*/ |
                   CR4_OSFXSR | BIT10 /*OSXMMEXCPT*/) & Cr4Fixed1);
}

/**
  Write one AP's park slot page: stub template + patched parameters + park
  guest code + the GDT/GDTR/far pointer the 64-bit entry needs.

  ONE definition, used both when the slot is first built (S3BuildParkVmcs, at
  arming time) and when it is re-published after the S3 reset
  (S3RepublishParkSlots).  The two used to be the same code inline, which is
  why a page the firmware had overwritten looked "armed" but contained someone
  else's code.

  @param[in] SlotPa   Physical address of the 4 KiB SIPI page.
  @param[in] CpuIndex AP whose slot this is (its Vmxon region and park VMCS).
  @param[in] SlotCr0  CR0 the stub loads.
  @param[in] SlotCr4  CR4 the stub loads.
**/
STATIC
VOID
S3FillParkSlot (
  IN UINTN   SlotPa,
  IN UINT32  CpuIndex,
  IN UINT32  SlotCr0,
  IN UINT32  SlotCr4
  )
{
  UINT8  *Slot = (UINT8 *)(UINTN)SlotPa;

  SetMem (Slot, SIZE_4KB, 0);
  CopyMem (Slot + PARK_SLOT_CODE_OFF, S3ParkStubTemplate,
           (UINTN)S3ParkStubTemplateEnd - (UINTN)S3ParkStubTemplate);
  *(UINT64 *)(Slot + PARK_SLOT_VMXON_OFF) = gVmxContext[CpuIndex].VmxonRegionPhys;
  *(UINT64 *)(Slot + PARK_SLOT_VMCS_OFF)  = gVmxContext[CpuIndex].ParkVmcsPhys;
  *(UINT32 *)(Slot + PARK_SLOT_CR0_OFF)   = SlotCr0;
  *(UINT32 *)(Slot + PARK_SLOT_CR3_OFF)   = (UINT32)gVmxHostBlock.Pml4Phys;
  *(UINT32 *)(Slot + PARK_SLOT_CR4_OFF)   = SlotCr4;
  CopyMem (Slot + PARK_SLOT_GUEST_OFF, mParkGuestCode, sizeof (mParkGuestCode));
  //
  // The 64-bit entry is reached through the host block's GDT (0x08 = 64-bit
  // code, 0x10 = flat data) and a 32-bit far pointer whose offset is this
  // slot's physical address plus the entry's offset inside the template.  Long
  // mode ignores the descriptor bases, so CS.base becomes 0 and the offset is
  // the linear address the stub then runs at (identity mapped).
  //
  CopyMem (Slot + PARK_SLOT_GDT_OFF, gVmxHostBlock.GuestGdt, 0x28);
  *(UINT16 *)(Slot + PARK_SLOT_GDTR_OFF + 0) = 0x27;
  *(UINT32 *)(Slot + PARK_SLOT_GDTR_OFF + 2) = (UINT32)(SlotPa + PARK_SLOT_GDT_OFF);
  *(UINT32 *)(Slot + PARK_SLOT_FARPTR_OFF + 0) =
    (UINT32)(SlotPa + (UINTN)(S3ParkStubEntry64 - S3ParkStubTemplate));
  *(UINT16 *)(Slot + PARK_SLOT_FARPTR_OFF + 4) = 0x08;
  *(UINT64 *)(Slot + PARK_SLOT_RSP_OFF) = (UINT64)(SlotPa + PARK_SLOT_SIZE);
}

/**
  Build or rebuild ONE AP's park VMCS and leave it CLEAR.

  Shared by the arm-time build (S3BuildParkVmcs) and the post-reset re-publish
  (S3RepublishParkSlots), so the two cannot diverge - the same reason
  S3FillParkSlot is shared.

  THE RE-PUBLISH NEEDS THE WHOLE REBUILD, NOT JUST A VMCLEAR.  The launch state
  and the guest/control fields live in VMCS memory and survive S3, while the
  CPU's own "launched" state does not.  After a resume the AP's OS bring-up runs
  on THIS VMCS: the park stub VMPTRLDed it and neither HandleSipi nor the SIPI
  trampoline ever switches back to the AP's cold-boot VMCS, so at the NEXT S3
  entry the AP is parked on it and the platform reset leaves it LAUNCHED in RAM.
  The next resume re-published the slot page but VMPTRLDed that stale VMCS and
  VMLAUNCH failed: Bochs `VMFAIL: VMLAUNCH with non-clear VMCS!` at
  0xbedb0000, then `AP1 (APIC 1) did not park` / `S3-REARM-FAIL step=6`
  (measured on the second flat-WinPE S3 cycle).  Even a VMCLEAR alone would
  leave the OS guest state in the page, not the cold-boot park shape.

  Rebuilding with the same VmxSetupVmcs* calls the arm path uses, then VMCLEARing
  it, restores BOTH the cold-boot park state and the CLEAR launch state.  The
  AMD-V re-park does the same with SvmApBuildParkVmcb (hw/svm/SvmAp.c).

  VMX operation must be active on the calling CPU and the BSP's VMCS must be
  present in gVmxContext[0] (true at arming and on both resume chains).  The
  BSP's VMCS is current again on return; a failure still VMCLEARs the park VMCS
  and restores the BSP VMCS so the caller fails closed with a clean root state.

  @param[in] CpuIndex  AP whose park VMCS is (re)built (1..NumCpus-1).
  @param[in] SlotPa    Physical address of its 4 KiB SIPI slot page.

  @retval EFI_SUCCESS  the park VMCS holds the cold-boot park shape and is
                       CLEAR; the BSP's VMCS is current again.
**/
STATIC
EFI_STATUS
S3RebuildParkVmcs (
  IN UINTN  CpuIndex,
  IN UINTN  SlotPa
  )
{
  VMX_CPU_CONTEXT  *Ctx;
  UINT64            ParkVmcsPhys;
  UINT32            Err;
  EFI_STATUS        Status;

  if (CpuIndex == 0 || CpuIndex >= SSE42HV_MAX_VCPU) {
    return EFI_INVALID_PARAMETER;
  }
  Ctx = &gVmxContext[CpuIndex];
  ParkVmcsPhys = Ctx->ParkVmcsPhys;
  if (ParkVmcsPhys == 0 || SlotPa == 0) {
    return EFI_NOT_STARTED;
  }

  Err = AsmVmptrld (ParkVmcsPhys);
  if (Err != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3: VMPTRLD park VMCS for AP%lu (0x%lx) err=%u\n",
            (UINT64)CpuIndex, ParkVmcsPhys, Err));
    //
    // The park VMCS could not be made current, so it cannot be rebuilt or
    // cleared.  Leave the BSP's VMCS current for the caller and fail closed.
    //
    (VOID)AsmVmptrld (gVmxContext[0].VmcsPhys);
    return EFI_DEVICE_ERROR;
  }

  Status = VmxSetupVmcsHost (Ctx);
  if (!EFI_ERROR (Status)) {
    Status = VmxSetupVmcsControls (Ctx);
  }
  if (!EFI_ERROR (Status)) {
    Status = VmxSetupVmcsParkGuest (Ctx, SlotPa);
  }
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3: park VMCS build for AP%lu failed: %r\n",
            (UINT64)CpuIndex, Status));
  }

  //
  // VMCLEAR is what resets the launch state in the VMCS memory, and a
  // partially configured VMCS must never be launched, so it runs on both the
  // success and the failure path.  (On the current VMCS VMCLEAR is legal: it
  // clears the VMCS and leaves no current VMCS.)  Failure here means the next
  // VMLAUNCH on this VMCS would VMfailValid with a non-clear VMCS.
  //
  Err = AsmVmclear (ParkVmcsPhys);
  if (Err != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3: VMCLEAR park VMCS for AP%lu err=%u - the park "
            "VMLAUNCH would fail on a non-clear VMCS\n",
            (UINT64)CpuIndex, Err));
    if (!EFI_ERROR (Status)) {
      Status = EFI_DEVICE_ERROR;
    }
  }

  //
  // Back to the BSP's own VMCS whatever happened above: the next VMX work on
  // this CPU (the BSP relaunch on the PI chain, or the wake-guest setup on the
  // legacy chain) must not run against the park VMCS.
  //
  Err = AsmVmptrld (gVmxContext[0].VmcsPhys);
  if (Err != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3: VMPTRLD BSP VMCS back err=%u after the AP%lu park "
            "VMCS rebuild\n", Err, (UINT64)CpuIndex));
    if (!EFI_ERROR (Status)) {
      Status = EFI_DEVICE_ERROR;
    }
  }
  return Status;
}

/**
  RE-PUBLISH every AP's park slot page after the platform reset, and REBUILD +
  CLEAR its park VMCS.

  WHY THE SLOT PAGE IS NEEDED (PI S3 path, measured): a SIPI vector starts the
  AP at `vector << 12` in the first MiB, so the park page has to live there.
  OVMF's S3 resume re-runs PEI, and PeiMpLib's GetWakeupBuffer() takes the
  HIGHEST free page below 1 MiB for its own AP wakeup buffer.  A DXE
  EfiReservedMemoryType page is not in the PEI HOB allocation list, so the
  firmware cannot see the park page: with it at 0x9F000 the firmware's buffer
  landed on top of it and the AP's SIPI ran firmware code (measured: `CPU1
  failed to report alive state`, then the fail-closed AP containment halted the
  BSP).  The allocation above therefore caps the PI path at 0x9EFFF, and this
  rewrite is the second guard.

  WHY THE PARK VMCS IS REBUILT TOO: see S3RebuildParkVmcs.  A resume rebuilds
  both from the same parameters the arm path used: the slot page is rewritten
  position-independently, and the VMCS is rebuilt and VMCLEARed so it holds the
  cold-boot park state and the CLEAR launch state even when the AP ran on that
  VMCS before the sleep (the second flat-WinPE S3 cycle).

  Called at the start of S3ReArmApsForOs, i.e. on both S3 resume chains, so a
  firmware that reuses the page, or an AP that left the VMCS launched, cannot
  leave a stale stub or a stale launch state behind on either.

  VMX operation must be active on the calling CPU.
**/
STATIC
VOID
S3RepublishParkSlots (
  VOID
  )
{
  UINTN   i;
  UINT64  Cr0Fixed0;
  UINT64  Cr0Fixed1;
  UINT64  Cr4Fixed0;
  UINT64  Cr4Fixed1;
  UINT32  SlotCr0;
  UINT32  SlotCr4;
  UINTN   Republished = 0;
  UINTN   Rebuilt = 0;
  UINTN   RebuildFailed = 0;

  Cr0Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED0);
  Cr0Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED1);
  Cr4Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED0);
  Cr4Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED1);
  SlotCr0 = S3ParkSlotCr0 (Cr0Fixed0, Cr0Fixed1);
  SlotCr4 = S3ParkSlotCr4 (Cr4Fixed0, Cr4Fixed1);

  for (i = 1; i < SSE42HV_MAX_VCPU; i++) {
    if (gVmxContext[i].ParkSlotAddr == 0 || gVmxContext[i].ParkVmcsPhys == 0) {
      continue;
    }
    S3FillParkSlot ((UINTN)gVmxContext[i].ParkSlotAddr, (UINT32)i, SlotCr0, SlotCr4);
    gVmxContext[i].ParkFlagAddr = gVmxContext[i].ParkSlotAddr + PARK_SLOT_FLAG_OFF;
    Republished++;

    //
    // Rebuild + VMCLEAR the VMCS FROM THE SAME COLD-BOOT BUILDER.  This is the
    // part that fixes the "VMLAUNCH with non-clear VMCS" on the second S3
    // cycle: the AP parked on its park VMCS at S3 entry (it was launched under
    // it during the previous resume), so that VMCS is still LAUNCHED in RAM
    // after the reset.  Rebuilding also restores the park guest state, which
    // the previous OS run overwrote.
    //
    if (EFI_ERROR (S3RebuildParkVmcs (i, (UINTN)gVmxContext[i].ParkSlotAddr))) {
      RebuildFailed++;
    } else {
      Rebuilt++;
    }
  }
  if (Republished != 0) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3 park: re-published %lu AP slot(s) after the reset - "
            "a SIPI now lands on our stub, not on firmware code that reused "
            "the page; rebuilt and VMCLEARed %lu park VMCS(es) (%lu failed)\n",
            (UINT64)Republished, (UINT64)Rebuilt, (UINT64)RebuildFailed));
  }
}

/**
  Bring every AP back under the hypervisor after the S3 reset and leave it in
  the cold-boot park state.

  The S3 reset resets EVERY CPU (Bochs: "cpu hardware reset ... Halting until
  SIPI" for each AP).  The AP therefore comes back with VMX off, its
  IA32_FEATURE_CONTROL cleared and paging off, while the in-RAM launch state
  still says "launched" (ApState == 3) from before the sleep.  That stale state
  is what makes the OS's own later SIPI a no-op: HandleSipi() returns early on
  ApState == 3, so the CPU never comes back and the resume stalls waiting for
  it.  Rebuilding the cold-boot shape (ApState 0, SipiPark, WaitForSipi) makes
  the OS's INIT-SIPI-SIPI take exactly the path it takes on a cold boot:
  HandleInit keeps the park, HandleSipi launches the trampoline.

  The AP is started into its park stub (INIT first; the SIPI fallback is the
  one that does the work, because an AP in WAIT_FOR_SIPI does not take an INIT
  exit).  The stub rebuilds the whole VMX environment from the reset state and
  leaves the AP halted inside VMX non-root.

  The park VMCS the stub launches is rebuilt from the cold-boot builder and
  VMCLEARed first (S3RepublishParkSlots -> S3RebuildParkVmcs).  The launch state
  lives in the VMCS memory, not in the reset CPU: after a previous resume the
  AP runs its OS bring-up ON that VMCS, so the next S3 entry leaves it LAUNCHED
  in RAM and an un-cleared VMLAUNCH VMfailsValid with "VMLAUNCH with non-clear
  VMCS" (measured: the second flat-WinPE S3 cycle, AP1 did not park, step=6).

  Runs in VMX root from the relocated image, after the platform reset: raw LAPIC
  MMIO only, no boot services.

  @param[in] ApicBase  Local APIC MMIO base (0 if unknown - APs are skipped).
  @param[in] NumCpus   CPU count (APs are indices 1..NumCpus-1).
  @param[in] Phase     Log tag: "S3 resume" or "S3 WAKE".

  @return Number of APs that reported the park flag.
**/
STATIC
UINTN
S3ReArmApsForOs (
  IN UINTN        ApicBase,
  IN UINTN        NumCpus,
  IN CONST CHAR8  *Phase
  )
{
  UINTN  i;
  UINTN  Parked = 0;
  UINTN  Spin;
  UINT64 Deadline;

  if (ApicBase == 0) {
    return 0;
  }

  //
  // The platform reset may have reused the park pages (OVMF's S3 wakeup buffer
  // is 0x9F000, the highest free page below 1 MiB, which is exactly where the
  // park page allocator lands on that firmware): rewrite every slot before any
  // SIPI is sent.  See S3RepublishParkSlots.
  //
  S3RepublishParkSlots ();

  //
  // The reset cleared the LAPIC's software-enable bit; INIT/SIPI delivery via
  // the ICR still needs it.
  //
  MmioOr32 (ApicBase + LAPIC_SVR_OFF, 0x100);

  for (i = 1; i < NumCpus && i < SSE42HV_MAX_VCPU; i++) {
    volatile UINT8  *Flag;

    if (gVmxContext[i].ParkSlotAddr == 0 || gVmxContext[i].ParkVmcsPhys == 0) {
      continue;
    }
    Flag = (gVmxContext[i].ParkFlagAddr != 0)
             ? (volatile UINT8 *)(UINTN)gVmxContext[i].ParkFlagAddr
             : NULL;

    //
    // Cold-boot park shape, BEFORE the INIT: a SIPI starts this CPU, the
    // OS's INIT only keeps the park, and no stale launch may suppress it.
    //
    gVmxContext[i].ApState       = 0;
    gVmxContext[i].SipiPark      = TRUE;
    gVmxContext[i].WaitForSipi   = TRUE;
    gVmxContext[i].ParkRequested = TRUE;
    if (Flag != NULL) {
      *Flag = 0;
    }

    if (!LapicSendIpi (ApicBase, gVmxContext[i].ApicId, IPI_INIT)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] %a: INIT IPI to AP%lu (APIC %u) stuck\n",
              Phase, (UINT64)i, gVmxContext[i].ApicId));
      continue;
    }

    //
    // Poll briefly for the INIT-exit park.  If it succeeded, skip the SIPIs
    // (the interpreter cannot run the 0F-prefixed park stub).
    //
    // v56 (audit M-7): v48/F-11 made every other root-mode poll TSC-bounded;
    // these two were left iteration-bounded only.  40M CpuPause() iterations
    // is a wide, unbounded-in-time window inside VMX root with IF=0.  The
    // iteration cap stays as the broken-TSC backstop; the deadline is what
    // bounds the wait in time.
    //
    if (Flag != NULL) {
      Deadline = AsmReadTsc () + Sse42HvTscMsToTicks (5);
      for (Spin = 0; Spin < 1000000; Spin++) {
        if (*Flag != 0) {
          break;
        }
        if ((INT64)(AsmReadTsc () - Deadline) >= 0) {
          break;
        }
        CpuPause ();
      }
      if (*Flag != 0) {
        Parked++;
        gVmxContext[i].ParkRequested = FALSE;
        continue;
      }
    }

    //
    // Fallback (the normal one after a real reset): SIPI the AP into its park
    // slot; the stub re-creates the VMX environment, publishes the park flag
    // and VMLAUNCHes into the cold-boot WAIT_FOR_SIPI park.  ONE SIPI only:
    // the park VMCS now enters in the WAIT_FOR_SIPI activity state, and a
    // SECOND SIPI delivered to that state is a reason-4 VM exit which
    // HandleSipi would turn into an OS trampoline launch at the park vector.
    //
    gVmxContext[i].ProbeSipiPending = 0;
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] %a: AP%lu park slot=0x%lx (SIPI vector 0x%lx) vmcs=0x%lx "
            "flag=0x%lx - sending the park SIPI\n",
            Phase, (UINT64)i, (UINT64)gVmxContext[i].ParkSlotAddr,
            (UINT64)(gVmxContext[i].ParkSlotAddr >> 12),
            gVmxContext[i].ParkVmcsPhys,
            (UINT64)gVmxContext[i].ParkFlagAddr));
    if (!LapicSendIpi (ApicBase, gVmxContext[i].ApicId,
                       IPI_SIPI (gVmxContext[i].ParkSlotAddr >> 12))) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] %a: SIPI to AP%lu (APIC %u) stuck\n",
              Phase, (UINT64)i, gVmxContext[i].ApicId));
      continue;
    }

    if (Flag == NULL) {
      continue;
    }
    //
    // v56 (audit M-7): time-bounded.  100 ms is generous for the AP's stub to
    // rebuild its VMX environment (VmxInitialize + VMLAUNCH under Bochs), but
    // it is a deadline, not 40M iterations of an unbounded-in-time loop.
    //
    Deadline = AsmReadTsc () + Sse42HvTscMsToTicks (100);
    for (Spin = 0; Spin < 40000000; Spin++) {
      if (*Flag != 0) {
        Parked++;
        // The park request has been satisfied: the OS's own INIT after the
        // resume must not be routed into the S3 park branch any more.
        gVmxContext[i].ParkRequested = FALSE;
        break;
      }
      if ((INT64)(AsmReadTsc () - Deadline) >= 0) {
        break;
      }
      CpuPause ();
    }
    if (*Flag == 0) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] %a: AP%lu (APIC %u) did not park\n",
              Phase, (UINT64)i, gVmxContext[i].ApicId));
    }
  }

  if (NumCpus > 1) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] %a: %lu/%lu AP(s) parked under the hypervisor\n",
            Phase, (UINT64)Parked, (UINT64)(NumCpus - 1)));
  }
  return Parked;
}

/**
  Build the VM86 guest state for the OS's 32-bit real-mode wake vector.

  This is the "fourth guest mode" of the design (section 5.7): the guest enters
  in VM86 at CS:IP = vector>>4 : vector&0xF exactly like the SIPI trampoline
  (SipiSetupVm86Guest) and the firmware thunk entry (VmxEnterVm86RealMode), but
  it has NO long-mode snapshot to return to.  When its `mov cr0` sets PE=1 the
  forward-continuation leave path (VmxLeaveWakeGuest) keeps the guest's own
  CS/RIP/CR0 and lets the OS build its own protected mode, paging and long mode.

  Two hard requirements carried over from the VM86 work:
    * CR4.VME must survive CR4_FIXED1, otherwise every `INT n` the OS's real-mode
      code issues is a #GP instead of hardware-walked IVT vectoring;
    * EFER.LME must be 0 and the IA-32e VM-entry control clear, or VM entry fails
      with "RFLAGS.VM with IA-32e".

  @param[in] Ctx     BSP context (the preserved, relocated-image instance).
  @param[in] Vector  The OS's published 32-bit firmware waking vector.

  @retval EFI_SUCCESS  the VMCS holds a legal VM86 guest at Vector.
**/
STATIC
EFI_STATUS
VmxSetupWakeVm86Guest (
  IN VMX_CPU_CONTEXT  *Ctx,
  IN UINT32            Vector
  )
{
  UINT64  Cr0Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED0);
  UINT64  Cr0Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED1);
  UINT64  Cr4Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED0);
  UINT64  Cr4Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED1);
  UINT64  GuestCr0;
  UINT64  GuestCr4;
  UINT64  Pdpt;
  UINTN   EntryCtls = 0;
  UINTN   Bitmap = 0;
  UINT32  CsBase;
  UINT32  CsSel;
  UINT32  Vm86Ar = 0x0000F3;            // present, DPL 3, data/code, accessed

  if (Vector == 0 || Vector >= 0x100000) {
    return EFI_INVALID_PARAMETER;
  }
  if (gVmxHostBlock.Tss == NULL || gVmxHostBlock.GuestGdt == NULL) {
    return EFI_UNSUPPORTED;
  }

  //
  // The real CR0/CR4 must be legal for a VM86 guest on a part with no
  // Unrestricted Guest: PE|PG are FIXED0, PAE is needed for the 4-entry PDPT,
  // and VME buys hardware INT vectoring.
  //
  GuestCr0 = (S3_WAKE_REAL_CR0 | CR0_PE | BIT31 | Cr0Fixed0) & Cr0Fixed1;
  GuestCr0 &= ~((UINT64)(BIT30 /*CD*/ | BIT29 /*NW*/));
  GuestCr4 = (Cr4Fixed0 | BIT5 /*PAE*/ | BIT0 /*VME*/) & Cr4Fixed1;

  Pdpt = (Ctx->S3WakePdpt32Phys != 0) ? Ctx->S3WakePdpt32Phys
                                      : gVmxHostBlock.Pdpt32Phys;
  if (Pdpt == 0) {
    return EFI_DEVICE_ERROR;
  }

  //
  // Guest/host masks: the pre-sleep launch already installed PE|PG|CD|NW for
  // CR0 and OSXSAVE|VMXE for CR4, but re-assert them - the wake guest depends on
  // its `mov cr0` writes being trapped (PE=1 leaves VM86 through the #GP handler,
  // and every later CR0.PG write comes through the CR-access exit).
  //
  VMX_WRITE_OR_FAIL (VMCS_CR0_GUEST_HOST_MASK, (UINTN)SSE42HV_GUEST_CR0_HOST_MASK);
  VMX_WRITE_OR_FAIL (VMCS_CR4_GUEST_HOST_MASK, (UINTN)SSE42HV_GUEST_CR4_HOST_MASK);
  //
  // The guest sees the architectural real-mode CR0 (PE=0, PG=0).  That is what
  // makes the OS's `mov %cr0,%eax / orb $PE / mov %eax,%cr0` sequence look like
  // a real-mode -> protected-mode transition instead of "paging is already on".
  //
  VMX_WRITE_OR_FAIL (VMCS_CR0_READ_SHADOW, S3_WAKE_REAL_CR0);
  //
  // v56 (audit "CR4/VMXE"): the wake guest is an AP-class launch and must
  // publish the same CR4 view as the other three: VMXE is hypervisor state and
  // never visible.  This site used to write GuestCr4 raw - and GuestCr4 is
  // built with Cr4Fixed0, which contains VMXE on every VT-x part - so the OS's
  // resume stub read back CR4.VMXE=1.  No OSXSAVE is requested here: the stub
  // starts in real mode, where the architectural CR4 has it clear, and its
  // later protected-mode write goes through the CR4-exit handler.
  //
  VMX_WRITE_OR_FAIL (VMCS_CR4_READ_SHADOW, VmxGuestCr4Shadow (GuestCr4, 0));

  VMX_WRITE_OR_FAIL (VMCS_GUEST_CR0, GuestCr0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_CR4, GuestCr4);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_CR3, (UINTN)Pdpt);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_DR7, 0x400);

  CsBase = Vector & 0xFFFF0;
  CsSel  = CsBase >> 4;
  VMX_WRITE_OR_FAIL (VMCS_GUEST_RIP, (UINTN)(Vector & 0xF));
  VMX_WRITE_OR_FAIL (VMCS_GUEST_RSP, 0xFFFE);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_RFLAGS, 0x20002);          // VM=1, IF=0, bit1

  VMX_WRITE_OR_FAIL (VMCS_GUEST_CS_SELECTOR, (UINTN)CsSel);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_CS_BASE, (UINTN)CsBase);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_CS_LIMIT, 0xFFFF);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_CS_ACCESS_RIGHTS, Vm86Ar);

  VMX_WRITE_OR_FAIL (VMCS_GUEST_SS_SELECTOR, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_SS_BASE, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_SS_LIMIT, 0xFFFF);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_SS_ACCESS_RIGHTS, Vm86Ar);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_DS_SELECTOR, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_DS_BASE, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_DS_LIMIT, 0xFFFF);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_DS_ACCESS_RIGHTS, Vm86Ar);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_ES_SELECTOR, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_ES_BASE, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_ES_LIMIT, 0xFFFF);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_ES_ACCESS_RIGHTS, Vm86Ar);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_FS_SELECTOR, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_FS_BASE, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_FS_LIMIT, 0xFFFF);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_FS_ACCESS_RIGHTS, Vm86Ar);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_GS_SELECTOR, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_GS_BASE, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_GS_LIMIT, 0xFFFF);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_GS_ACCESS_RIGHTS, Vm86Ar);

  //
  // TR: the hypervisor's own zero-filled 64-bit TSS, exactly as
  // VmxWriteVm86Tr (VmxExit.c) programs it for a VM86 guest.  VM entry validates
  // it, and with CR4.VME the CPU reads the 32-byte VME interrupt redirection
  // bitmap out of it at (I/O map base - 32); all zeroes redirects every vector
  // through the V86 IVT, which is what real-mode code expects.  LDTR unusable.
  //
  VMX_WRITE_OR_FAIL (VMCS_GUEST_TR_SELECTOR,
                     (UINTN)(gVmxHostBlock.GuestTrSelector & 0xFFF8));
  //
  // H-2: the BSP's own guest TSS slot (its VME redirection bitmap).
  //
  VMX_WRITE_OR_FAIL (VMCS_GUEST_TR_BASE,
                     (UINTN)VmxHostTssForCpu ((UINTN)(Ctx - gVmxContext), TRUE));
  VMX_WRITE_OR_FAIL (VMCS_GUEST_TR_LIMIT, 0x67);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_TR_ACCESS_RIGHTS, 0x8B);       // busy 64-bit TSS
  VMX_WRITE_OR_FAIL (VMCS_GUEST_LDTR_SELECTOR, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_LDTR_BASE, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_LDTR_LIMIT, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_LDTR_ACCESS_RIGHTS, VMX_SEG_UNUSABLE);

  //
  // In VM86 the vectors are the real-mode IVT at linear 0: GDTR/IDTR must be
  // 0/0xFFFF or VM entry rejects the guest (a long-mode GDT limit is invalid for
  // a VM86 guest).  LGDT/LIDT executed by the guest are virtualised by the #GP
  // handler, which is what lets the OS install its own tables before the
  // protected-mode transition.
  //
  VMX_WRITE_OR_FAIL (VMCS_GUEST_GDTR_BASE, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_GDTR_LIMIT, 0xFFFF);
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
  VMX_WRITE_OR_FAIL (VMCS_CTRL_ENTRY_INSTR_LENGTH, 0);

  //
  // A legacy VM86 guest must not be entered as IA-32e: clear the entry control
  // here (the preserved VMCS still has it set from the OS's long-mode guest) and
  // clear LME/LMA in the EFER shadow.
  //
  if (VmxRead (VMCS_CTRL_ENTRY, &EntryCtls) == EFI_SUCCESS) {
    (VOID)VmxWrite (VMCS_CTRL_ENTRY, (UINT32)EntryCtls & ~VM_ENTRY_LONG_MODE);
  }
  VmxSetGuestEfer (Ctx, Ctx->GuestEfer & ~(UINT64)(BIT8 | BIT10));

  //
  // #GP interception is what turns the guest's privileged instructions into
  // emulated transitions; it is armed only while this CPU is in VM86 and dropped
  // by the leave path.
  //
  if (VmxRead (VMCS_CTRL_EXCEPTION_BITMAP, &Bitmap) == EFI_SUCCESS) {
    (VOID)VmxWrite (VMCS_CTRL_EXCEPTION_BITMAP,
                    (UINT32)(Bitmap | EXCEPTION_BITMAP_GP));
  }

  Ctx->WakeGuestMode = TRUE;
  Ctx->WakeVm86Phase = TRUE;

  //
  // V32: the wake guest starts in VM86, and a VM86 guest's hardware interrupt
  // must be delivered through the real-mode IVT by software - so
  // external-interrupt exiting and ACK-on-exit must be armed BEFORE the
  // VMLAUNCH.  This path calls AsmVmlaunch directly and never runs the
  // dispatcher tail that keeps the arming in step on every other VM86
  // transition, hence the explicit call.
  //
  if (EFI_ERROR (VmxSetVm86InterruptArming (0, TRUE))) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 WAKE: could not arm VM86 interrupt exiting - the wake "
            "guest's maskable interrupts will not be IVT-delivered\n"));
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 WAKE: VM86 guest: vector 0x%x -> CS=%04x base=0x%x "
          "rip=0x%x, cr0=0x%lx cr4=0x%lx cr3=0x%lx efer=0x%lx vme=%u\n",
          Vector, CsSel, CsBase, (UINT32)(Vector & 0xF), GuestCr0, GuestCr4,
          Pdpt, Ctx->GuestEfer, (UINT32)(((GuestCr4 & BIT0) != 0) ? 1 : 0)));
  return EFI_SUCCESS;
}


/**
  Stage 3: the C entry the 64-bit part of the wake stub calls.

  Runs after the platform's S3 reset, in long mode on the identity page tables,
  from the RELOCATED IMAGE COPY (reserved memory).  Its job is to bring VMX back
  up and VMLAUNCH into the OS's own wake vector as a VM86 guest.

  There is no UEFI here: no boot services, no original image.  The only inputs
  are the wake page (argument) and the preserved context/arena.

  @param[in] WakePage  Physical (== virtual) address of the wake page.
**/
VOID
EFIAPI
S3WakeChainEntry (
  IN UINTN  WakePage
  )
{
  UINT8            *P = (UINT8 *)WakePage;
  VMX_CPU_CONTEXT  *Ctx = &gVmxContext[0];
  UINT64            FeatureCtl;
  UINT32            Vector;
  UINT32            Err;
  UINTN             ApicBase;
  EFI_STATUS        Status;

  //
  // The reset killed the UART (Bochs re-inits the 16550); bring it back before
  // anything is logged.  Same first step as the PI re-arm path.
  //
  SerialPortInitialize ();

  //
  // v37: the S3 wake path reprograms guest CR0/CR3/CR4 directly (the wake guest
  // runs its own page tables) and the reset has invalidated every translation
  // as far as the guest is concerned.  Re-initialise the instruction-fetch
  // translation cache here: empty, and DISABLED until this CPU's VMCS controls
  // are re-established (VmxSetupVmcsControls re-decides from the readback).
  //
  VmxFetchCacheInit ();
  DEBUG ((DEBUG_INFO,
          "\n[Sse42Hv] S3 WAKE: stage 3 (C) entered, wake page 0x%lx, "
          "vector 0x%x\n", (UINT64)WakePage,
          *(volatile UINT32 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_OSVECTOR)));

  if (*(volatile UINT32 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_MAGIC_LO) != S3_WB_MAGIC_LO_VAL ||
      *(volatile UINT32 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_MAGIC_HI) != S3_WB_MAGIC_HI_VAL) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] S3 WAKE: wake block magic mismatch - halting\n"));
    Sse42HvPanicFatalBoot (Sse42HvPanicPathS3WakeFailure, 0xE8, 1);
  }
  Vector = *(volatile UINT32 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_OSVECTOR);
  if (Vector == 0 || Vector >= 0x100000) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 WAKE: OS vector 0x%x unusable - halting (never fall "
            "through to the OS image on bare metal)\n", Vector));
    Sse42HvPanicFatalBoot (Sse42HvPanicPathS3WakeFailure, 0xE8, 2);
  }

  //
  // Leave the FACS the way the guest left it.  The publish overwrote
  // FIRMWARE_WAKING_VECTOR with our stub (and zeroed X_FIRMWARE_WAKING_VECTOR)
  // so the platform would start THIS stub; the platform has now consumed that
  // vector and control is here.  Restoring the guest's own fields is what makes
  // a second suspend possible: the next SLP_EN trap calls
  // S3WakeChainPublishEx(), which reads the FACS again.  An OS that publishes
  // its vector once - or the synthetic S3 launcher blob, which cannot reach the
  // FACS from the VM86 wake guest - would otherwise hand the hypervisor our own
  // stub address as the "guest vector", and the next wake chain would enter
  // the stub page as a guest instead of the OS.
  //
  {
    UINT64          FacsPa = *(volatile UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_FACS);
    UINT64          Raw32  = *(volatile UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_OSVEC32_RAW);
    UINT64          Raw64  = *(volatile UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_OSVEC64_RAW);
    volatile UINT8  *Facs;

    if (FacsPa != 0) {
      Facs = (volatile UINT8 *)(UINTN)FacsPa;
      *(volatile UINT32 *)(UINTN)(Facs + 0x0C) = (UINT32)Raw32;
      //
      // Only write the ACPI 2.0+ field when the guest's own value was
      // non-zero: then the field exists (the publish only read it when the
      // FACS advertised it) and we zeroed it.  A zero original is already the
      // current value, and a FACS without the field is left untouched.
      //
      if (Raw64 != 0) {
        *(volatile UINT64 *)(UINTN)(Facs + 0x18) = Raw64;
      }
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] S3 WAKE: FACS 0x%lx restored to the guest's vectors "
              "(FWV=0x%x X_FWV=0x%lx) - a later S3 re-publishes the stub\n",
              FacsPa, (UINT32)Raw32, Raw64));
    }
  }

  //
  // Which rebuild path?  The wake block names the backend, so the decision was
  // made BEFORE the reset (in the SLP_EN trap) and survives it.  The AMD-V
  // entry re-enables SVM from the reset state and VMRUNs the guest at the
  // stashed vector; it halts on every failure (fail closed) and never returns
  // on success.  NEVER fall through to the VT-x code for an AMD-V block: a
  // VMXON on a K8 is a #UD at CPL 0 with no IDT, i.e. a reset loop.
  //
  if (*(volatile UINT32 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_BACKEND) ==
      S3_WAKE_BACKEND_SVM) {
    if (S3SvmWakeEntry (WakePage)) {
      return;                       // the AMD-V entry returned (it halted)
    }
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 WAKE: the block names the AMD-V backend but this build "
            "has no AMD-V wake entry - halting (never run the OS bare)\n"));
    Sse42HvPanicFatalBoot (Sse42HvPanicPathS3WakeFailure, 0xE8, 10);
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 WAKE: block: vmxon=0x%lx vmcs=0x%lx pml4=0x%lx pdpt32=0x%lx "
          "cr0=0x%lx cr4=0x%lx cpu=%u\n",
          *(volatile UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_VMXON),
          *(volatile UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_VMCS),
          *(volatile UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_PML4),
          *(volatile UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_PDPT32),
          *(volatile UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_CR0),
          *(volatile UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_CR4),
          *(volatile UINT32 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_CPUCOUNT)));

  //
  // DIAGNOSTIC: what the AP park machinery looks like after the reset.  The
  // flag is set by the parked AP itself (INIT-exit park, or the park guest
  // after the SIPI fallback), and the state it is in is what decides whether
  // the OS's own INIT-SIPI-SIPI can bring that CPU back under the hypervisor
  // after the resume.  Read-only: nothing here touches the AP.
  //
  {
    UINTN  Ap;

    for (Ap = 1; Ap < Ctx->S3NumCpus && Ap < SSE42HV_MAX_VCPU; Ap++) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] S3 WAKE: AP%lu park slot=0x%lx flag=0x%lx vmcs=0x%lx "
              "flag_value=%u\n",
              (UINT64)Ap, (UINT64)gVmxContext[Ap].ParkSlotAddr,
              (UINT64)gVmxContext[Ap].ParkFlagAddr,
              gVmxContext[Ap].ParkVmcsPhys,
              (UINT32)((gVmxContext[Ap].ParkFlagAddr != 0)
                         ? *(volatile UINT8 *)(UINTN)gVmxContext[Ap].ParkFlagAddr
                         : 0xFF)));
    }
  }

  //
  // XCR0 is architecturally reset on EVERY core by the S3 platform reset, but
  // the per-CPU shadow in this (relocated) image is plain RAM and still holds
  // the value the guest had before the sleep (usually 0x3, SSE enabled).  The
  // reset happens here, before the wake guest runs, so an OS wake path that
  // reads XGETBV sees the architectural 0x1 and has to re-establish the
  // OSXSAVE contract instead of inheriting a stale one.  The AP entries are
  // reset too: the platform reset applies to them as well.
  //
  {
    UINTN  Cpu;

    XsaveResetCpu (0);                    // the BSP always comes back here
    for (Cpu = 1; Cpu < Ctx->S3NumCpus && Cpu < SSE42HV_MAX_VCPU; Cpu++) {
      XsaveResetCpu (Cpu);
    }
  }

  //
  // IA32_FEATURE_CONTROL: the S3 CPU reset clears it on this emulator.  If it is
  // unlocked, lock it with VMX-outside-SMX; if it is locked without VMX we can
  // never re-arm.  Same policy as S3VmxReArm.
  //
  FeatureCtl = AsmReadMsr64 (MSR_IA32_FEATURE_CONTROL);
  if ((FeatureCtl & 1) == 0) {
    AsmWriteMsr64 (MSR_IA32_FEATURE_CONTROL, FeatureCtl | 1 | 4);
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3 WAKE: IA32_FEATURE_CONTROL 0x%lx re-locked with "
            "VMX-outside-SMX\n", FeatureCtl));
  } else if ((FeatureCtl & 4) == 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 WAKE: FEATURE_CONTROL locked without VMX - cannot "
            "re-arm, halting\n"));
    Sse42HvPanicFatalBoot (Sse42HvPanicPathS3WakeFailure, 0xE8, 3);
  }

  AsmWriteCr4 (AsmReadCr4 () | CR4_VMXE);
  Err = AsmVmxon (Ctx->VmxonRegionPhys);
  if (Err != 0) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] S3 WAKE: VMXON(0x%lx) err=%u - halting\n",
            Ctx->VmxonRegionPhys, Err));
    Sse42HvPanicFatalBoot (Sse42HvPanicPathS3WakeFailure, 0xE8, 4);
  }

  //
  // VMCLEAR first: the VMCS memory survived the reset, but the CPU's "launched"
  // state did not.  Same reason the PI path does it.
  //
  Err = AsmVmclear (Ctx->VmcsPhys);
  if (Err != 0) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] S3 WAKE: VMCLEAR err=%u - halting\n", Err));
    Sse42HvPanicFatalBoot (Sse42HvPanicPathS3WakeFailure, 0xE8, 5);
  }
  Err = AsmVmptrld (Ctx->VmcsPhys);
  if (Err != 0) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] S3 WAKE: VMPTRLD err=%u - halting\n", Err));
    Sse42HvPanicFatalBoot (Sse42HvPanicPathS3WakeFailure, 0xE8, 6);
  }

  //
  // The S3 reset put every AP back in WAIT_FOR_SIPI with VMX off.  Bring them
  // under the hypervisor now, BEFORE the OS wake vector runs and before the
  // OS's own INIT-SIPI-SIPI: S3ReArmApsForOs restarts each AP into its park
  // stub (which rebuilds VMX from the reset state) and leaves it in the
  // cold-boot park shape, so the OS's later INIT-SIPI-SIPI goes through
  // HandleInit/HandleSipi and launches the trampoline exactly like a cold boot.
  // Without this the guest resumes with only the BSP: the OS's SIPI is a no-op
  // on a stale ApState == 3 and never starts CPU1.
  //
  ApicBase = (UINTN)(AsmReadMsr64 (MSR_IA32_APIC_BASE) & ~(UINT64)0xFFF);
  {
    UINTN  Parked   = S3ReArmApsForOs (ApicBase, Ctx->S3NumCpus, "S3 WAKE");
    UINTN  Expected = (Ctx->S3NumCpus > 1) ? (Ctx->S3NumCpus - 1) : 0;

    //
    // v53 (audit F-07): a partial AP park is fail-open.  An AP that did not
    // park is outside VMX, so the OS's post-resume INIT-SIPI would start it on
    // bare metal.  Refuse to continue rather than resume with missing CPUs.
    //
    if (Parked != Expected) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3 WAKE: only %lu/%lu AP(s) parked - resuming would "
              "run the OS on bare-metal CPUs; halting (fail-closed)\n",
              (UINT64)Parked, (UINT64)Expected));
      Sse42HvPanicFatalBoot (Sse42HvPanicPathS3WakeFailure, 0xE8, 7);
    }
  }

  //
  // Build the OS wake guest.  Deliberately NOT AsmVmxLaunchTrampoline(): that
  // captures THIS function's RIP/RSP/RFLAGS as the guest state, which is the
  // opposite of what is wanted here - the guest is the OS's vector, in the OS's
  // mode, with the OS's registers.
  //
  Status = VmxSetupWakeVm86Guest (Ctx, Vector);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 WAKE: wake-guest VMCS build failed (%r) - halting\n",
            Status));
    Sse42HvPanicFatalBoot (Sse42HvPanicPathS3WakeFailure, 0xE8, 8);
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 WAKE: VMLAUNCH -> VM86 guest at CS:IP = %04x:%04x "
          "(linear 0x%x), the OS's own wake vector\n",
          (UINT32)((Vector >> 4) & 0xFFFF), (UINT32)(Vector & 0xF), Vector));

  Err = AsmVmlaunch ();
  //
  // Reached only when VM entry failed: the host state is the preserved one, so
  // the exit trampoline never ran and we are still on this stack.
  //
  {
    UINTN  InstrErr = 0;

    (VOID)AsmVmread (VMCS_RO_INSTR_ERROR, &InstrErr);
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 WAKE: VMLAUNCH failed err=%u instr_error=0x%lx - "
            "halting\n", Err, (UINT64)InstrErr));
  }
  Sse42HvPanicFatalBoot (Sse42HvPanicPathS3WakeFailure, 0xE8, 9);
}

// ---------------------------------------------------------------------------
// S3 park-slot allocation (v42: split out of S3BuildParkSlots).
//
// The root-mode window must not contain boot services: from the first CR4.VMXE
// write (VmxInitialize) until VMLAUNCH the CPU is in VMX root, so an EDK2 boot
// service that raises/lowers a TPL_NOTIFY lock there drives the TPL machinery
// through an invalid transition (ASSERTed; with PcdDebugPropertyMask=0x6 the
// ASSERT is compiled out, and a restore that lands below TPL_HIGH re-enables
// interrupts - OVMF's NestedInterruptTplLib logged "Interrupts enabled at
// TPL_HIGH_LEVEL" on exactly that path).  So everything that calls gBS or a
// firmware protocol is done in S3ResumePrepare BEFORE the window; only the VMX
// instruction part (S3BuildParkVmcs: VMPTRLD/VMCLEAR, no gBS) runs inside it.
//
// Shared by BOTH S3 arming paths:
//   * the PI path (S3ResumePrepare, boot-script dispatch re-arm);
//   * the LEGACY wake-chain path (no EFI_S3_SAVE_STATE_PROTOCOL).  That branch
//     used to return before this allocation, so S3PerformArmedSleep found every
//     ParkSlotAddr == 0, skipped every AP ("S3 entry: 0/1 AP(s) parked") and a
//     2-CPU legacy resume came back with only the BSP alive.  The park
//     machinery is the same on both paths: an AP parked here (INIT-exit park,
//     or the SIPI fallback into the park stub) is in exactly the state the
//     resume side restarts from.
//
// Preconditions: the per-CPU gVmxContext exists (VmxHostPrepare) and every AP's
// initial APIC ID has been published (DxeMain does that before VmxHostPrepare;
// the MpServices fallback below is a safety net for the firmware CPUs).
// ---------------------------------------------------------------------------
STATIC
EFI_STATUS
S3AllocateParkSlots (
  IN  EFI_MP_SERVICES_PROTOCOL  *MpServices,
  IN  UINTN                      NumCpus,
  IN  EFI_PHYSICAL_ADDRESS       MaxAddress,  ///< highest address a park page may end at
  OUT EFI_PHYSICAL_ADDRESS      *Pages,       ///< [8] park pages
  OUT UINTN                     *ApCountOut
  )
{
  EFI_STATUS            Status;
  UINTN                 i;
  UINTN                 ApCount;

  if ((Pages == NULL) || (ApCountOut == NULL) || (NumCpus == 0)) {
    return EFI_INVALID_PARAMETER;
  }
  *ApCountOut = 0;

  //
  // One 4 KiB page below 1 MiB PER AP, reserved so the OS can never reuse it.
  //
  // The SIPI vector is an 8-bit (vector << 12) page number, so it reaches the
  // whole first MiB (vectors 0x00-0xFF -> 0x00000-0xFF000) - it is NOT limited
  // to the first 64 KiB, which is only the selector<<4 mental model.  Clover /
  // SeaBIOS has no free page below 64 KiB at driver entry (measured:
  // AllocateMaxAddress 0xFFFF returns EFI_OUT_OF_RESOURCES, which is how the
  // 2-CPU legacy cycle got "armed WITHOUT park slots"), while a page below
  // 1 MiB is routinely available (0x83000 in the same run).
  //
  // The page base IS the SIPI vector (vector = page >> 12) and the AP always
  // starts at offset 0 of that page, so every AP needs its own page.  The old
  // layout packed 256-byte slots into ONE page; with two or more APs every
  // vector resolved to the same page and AP2..APn executed AP1's slot code
  // (AP1's VMXON region, AP1's park VMCS).  A 2-CPU platform cannot show it
  // because it has exactly one AP, which is why the packing survived: on a
  // 3+ CPU platform the second parked AP would VMPTRLD and VMLAUNCH another
  // CPU's park VMCS.
  //
  // The slot's own layout (PARK_SLOT_*) is still 256 bytes inside its page.
  //
  ApCount = NumCpus - 1;
  if (ApCount > 8) {
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] S3: %lu APs exceed the 8 park pages this driver supports "
            "(one SIPI page per AP) - capping, S3 stays disarmed\n",
            (UINT64)ApCount));
    return EFI_UNSUPPORTED;
  }

  for (i = 0; i < ApCount; i++) {
    EFI_PHYSICAL_ADDRESS  Page;

    Page = MaxAddress;              // AllocateMaxAddress: highest page <= MaxAddress
    Status = gBS->AllocatePages (
                     AllocateMaxAddress,
                     EfiReservedMemoryType,
                     1,
                     &Page
                     );
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_WARN,
              "[Sse42Hv] S3: no free page below 1MB for park slot %lu (%r) - "
              "S3 stays REFUSED\n", (UINT64)i, Status));
      return Status;
    }
    if ((Page & 0xFFF) != 0 ||
        ((UINTN)Page + SIZE_4KB) > 0x100000 ||
        (VmxHostVaToPa ((VOID *)(UINTN)Page) != (UINT64)Page)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3: park page 0x%lx unusable (must be 4 KiB aligned, "
              "SIPI-reachable and identity mapped; phys 0x%lx)\n",
              (UINT64)Page, VmxHostVaToPa ((VOID *)(UINTN)Page)));
      return EFI_DEVICE_ERROR;
    }
    Pages[i] = Page;
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 park: %lu SIPI page(s) below 1 MiB%a\n",
          (UINT64)ApCount,
          (ApCount != 0) ? "" : " (no APs to park)"));

  //
  // APIC IDs (initial xAPIC ID, the same key VmxInitApicIdMap uses).  Never
  // overwrite an ID DxeMain already published (firmware CPUs and self-started
  // CPUs, the latter from the MADT): GetProcessorInfo() fails for a
  // self-started CPU, so the old "index as fallback" assignment replaced a
  // correct MADT ID with a bogus one.  0 is the sentinel.
  //
  for (i = 0; i < NumCpus; i++) {
    EFI_PROCESSOR_INFORMATION  Info;

    gVmxContext[i].Present = TRUE;
    if (MpServices != NULL &&
        !EFI_ERROR (MpServices->GetProcessorInfo (MpServices, i, &Info))) {
      gVmxContext[i].ApicId = (UINT32)Info.ProcessorId;
    } else if (gVmxContext[i].ApicId == 0) {
      gVmxContext[i].ApicId = (UINT32)i;    // fallback: index as APIC ID
    }
  }

  *ApCountOut = ApCount;
  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// S3BuildParkVmcs - VMX-only half of the old S3BuildParkSlots.
//
// Preconditions: VMX is initialised on the BSP, the BSP VMCS is still CLEAR
// (the BSP launch has not happened) and every AP's VMXON region is built
// (firmware APs or self-started CPUs ran VmxInitializeForCpu).  Issues
// VMPTRLD/VMCLEAR only - no boot services, so it is safe inside the root-mode
// window.
// ---------------------------------------------------------------------------
STATIC
EFI_STATUS
S3BuildParkVmcs (
  IN UINTN                        NumCpus,
  IN CONST EFI_PHYSICAL_ADDRESS  *Pages,
  IN UINTN                        ApCount
  )
{
  EFI_STATUS  Status;
  UINT8      *Slot;
  UINTN       i;
  UINT64      Cr0Fixed0;
  UINT64      Cr0Fixed1;
  UINT64      Cr4Fixed0;
  UINT64      Cr4Fixed1;
  UINT32      SlotCr0;
  UINT32      SlotCr4;

  if ((Pages == NULL) || (ApCount == 0)) {
    return EFI_SUCCESS;
  }

  //
  // The park stub has to re-create the whole VMX environment from a cold CPU
  // reset (see the template above), so compute the CR0/CR4 it loads from the
  // CPU's own VMX capability MSRs and point its CR3 at the host block's
  // identity PML4 (reserved memory that survives S3).  These are the same
  // fixed-bit rules the wake stub's 16-bit stage uses - shared with the
  // post-reset re-publish below, so the two can never disagree.
  //
  Cr0Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED0);
  Cr0Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED1);
  Cr4Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED0);
  Cr4Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED1);
  SlotCr0 = S3ParkSlotCr0 (Cr0Fixed0, Cr0Fixed1);
  SlotCr4 = S3ParkSlotCr4 (Cr4Fixed0, Cr4Fixed1);
  if (gVmxHostBlock.Pml4Phys == 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3: no host identity PML4 - the park stub cannot "
            "rebuild the post-reset paging environment; APs will not park\n"));
  }

  //
  // Every step below issues VMX instructions (VMPTRLD/VMCLEAR), which are only
  // defined inside VMX operation.  If VMXON has not RUN on this CPU yet the
  // VMPTRLD would raise #UD and kill the boot: return EFI_UNSUPPORTED and let
  // the caller keep S3 disarmed (the caller logs it).  Note this is now checked
  // at the right time: v42 moved the S3 arming phases after VmxInitialize, so
  // VmxOn is TRUE whenever this function is reached on the normal path.
  //
  if (!gVmxContext[0].VmxOn) {
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] S3: park VMCS build skipped - VMX not armed yet "
            "(deferred VMXON); APs will not be parked at S3 entry\n"));
    return EFI_UNSUPPORTED;
  }

  //
  // The template carries its own data block (pinned at PARK_SLOT_* offsets by
  // '. = S3ParkStubTemplate + N'), so it must fit inside one slot; the code
  // itself must stay below the parameter block, which the assembler enforces
  // (a '. = ... + 0x100' that moves backwards is a build error).  This is the
  // runtime belt-and-braces check; refuse to arm rather than park an AP into a
  // slot the template cannot fit in.
  //
  if ((UINTN)(S3ParkStubTemplateEnd - S3ParkStubTemplate) > PARK_SLOT_SIZE) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3: park stub template %lu B does not fit in a %u B "
            "slot - S3 stays REFUSED\n",
            (UINT64)(UINTN)(S3ParkStubTemplateEnd - S3ParkStubTemplate),
            (UINT32)PARK_SLOT_SIZE));
    return EFI_DEVICE_ERROR;
  }

  for (i = 1; i < NumCpus; i++) {
    VOID  *ParkVmcs;
    UINTN  ParkVmcsPhys;

    Slot = (UINT8 *)(UINTN)Pages[i - 1];      // each AP owns a SIPI page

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

    //
    // Publish the addresses BEFORE the build: S3RebuildParkVmcs reads
    // ParkVmcsPhys from the context and issues VMPTRLD / setup / VMCLEAR, the
    // same helper the post-reset re-publish uses (see S3RebuildParkVmcs), and
    // leaves the BSP's own VMCS current again on both success and failure.
    //
    gVmxContext[i].ParkVmcsPhys  = (UINT64)ParkVmcsPhys;
    gVmxContext[i].ParkSlotAddr  = (UINT32)(UINTN)Slot;
    gVmxContext[i].ParkFlagAddr  = (UINT32)(UINTN)(Slot + PARK_SLOT_FLAG_OFF);

    Status = S3RebuildParkVmcs (i, (UINTN)Slot);
    if (EFI_ERROR (Status)) {
      //
      // v53 (audit F-06): a failed park build must NOT leave the AP's partially
      // configured park VMCS as the current VMCS.  S3RebuildParkVmcs VMCLEARs
      // it and reloads the BSP VMCS before returning, so the caller's BSP
      // VMLAUNCH cannot run on the park VMCS with AP host state.
      //
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3: park VMCS setup failed for AP%lu: %r; BSP VMCS "
              "restored (S3 stays REFUSED)\n", (UINT64)i, Status));
      return Status;
    }

    *(UINT64 *)(Slot + PARK_SLOT_VMCS_OFF) = (UINT64)ParkVmcsPhys;

    //
    // Build the slot CONTENT through the same helper the post-reset re-publish
    // uses, so the two can never drift (see S3RepublishParkSlots).
    //
    S3FillParkSlot ((UINTN)Slot, (UINT32)i, SlotCr0, SlotCr4);
    //
    // NOTE: S3Armed is deliberately NOT set here - the caller sets it only
    // once the whole arming (dispatch hook or wake-chain publish) exists.
    // A mid-loop failure must not leave a half-armed state where the entry
    // path lets the machine sleep but nothing re-arms it on resume.
    //
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 park: %lu AP page(s), first=0x%lx, stub %lu B "
          "(slot %u B, code<%x, params 0x%x, flag 0x%x, guest 0x%x), "
          "park=%a\n",
          (UINT64)ApCount,
          (UINT64)((ApCount != 0) ? Pages[0] : 0),
          (UINT64)(UINTN)(S3ParkStubTemplateEnd - S3ParkStubTemplate),
          (UINT32)PARK_SLOT_SIZE, (UINT32)PARK_SLOT_CODE_MAX,
          (UINT32)PARK_SLOT_PARAMS_OFF, (UINT32)PARK_SLOT_FLAG_OFF,
          (UINT32)PARK_SLOT_GUEST_OFF,
          gVmxHostBlock.VmxMiscWaitForSipiHw ? "WAIT_FOR_SIPI" : "HLT"));
  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// S3 arming plan.  v42 split the old S3ResumeInit into three phases so the
// root-mode window cannot contain a boot service:
//
//   S3ResumePrepare : BEFORE RaiseTPL - PCD gates, LocateProtocol, every
//                     AllocatePages (wake page, park pages), APIC IDs.
//   S3ResumeArm     : INSIDE the window, after VmxInitialize - VMX instruction
//                     part only (park VMCS build + legacy field publication).
//   S3ResumeFinish  : AFTER VMLAUNCH and RestoreTPL (guest mode) - the PI
//                     boot-script dispatch entry (a firmware protocol call that
//                     allocates), then S3Armed becomes visible.
// ---------------------------------------------------------------------------
typedef struct {
  BOOLEAN                      Enabled;      ///< Prepare succeeded
  BOOLEAN                      PiPath;       ///< EFI_S3_SAVE_STATE_PROTOCOL found
  BOOLEAN                      ArmOk;        ///< Arm completed; Finish may arm
  BOOLEAN                      DispatchOk;   ///< PI boot-script entry registered
  EFI_S3_SAVE_STATE_PROTOCOL  *SaveState;
  UINTN                        NumCpus;
  UINTN                        ApCount;
  EFI_PHYSICAL_ADDRESS         ParkPages[8];
} S3_ARM_PLAN;

STATIC S3_ARM_PLAN  mS3Plan;

/**
  Phase 1 (boot services allowed): decide whether S3 can be armed at all and
  perform every allocation/protocol lookup the arming needs.

  Must run after VmxHostPrepare (per-CPU contexts) and after AP bring-up (APIC
  IDs, AP VMXON regions) and BEFORE VmxInitialize (the CR4.VMXE write opens the
  root-mode window).

  @retval EFI_SUCCESS      armed pending S3ResumeArm/S3ResumeFinish.
  @retval EFI_UNSUPPORTED  S3 stays disarmed (PCD gates / no usable path).
  @retval others           allocation/allocation-adjacent failure.
**/
EFI_STATUS
S3ResumePrepare (
  IN EFI_MP_SERVICES_PROTOCOL  *MpServices,
  IN UINTN                      NumCpus
  )
{
  EFI_STATUS  Status;
  UINTN       i;
  BOOLEAN     SvmBackend;
  BOOLEAN     ForceWakeChain;

  ZeroMem (&mS3Plan, sizeof (mS3Plan));

  if (NumCpus < 1 || NumCpus > SSE42HV_MAX_VCPU) {
    return EFI_INVALID_PARAMETER;
  }

  //
  // v37: arming S3 programs guest CR3/CR0 for the park and wake contexts
  // directly, and the S3 resume starts from a CPU reset.  Drop the fetch
  // translations now; the wake entry re-initialises the cache itself.
  // (Pure software state: safe before the window.)
  //
  VmxFetchCacheFlushAll ();

  //
  // S3 IS NOT OPTIONAL, AND IT HAS NO BUILD SWITCH.
  //
  // The user's directive is explicit: "if it works on the emulator, it is
  // not optional, it will always be compiled in".  The old
  // PcdSse42HvS3Enable / PcdSse42HvS3TestArm gates are GONE from this path:
  // every build arms S3 whenever the platform can service it.  A guest offered
  // an S3 the hypervisor cannot survive is the one outcome that must never
  // happen, and refusing S3 entirely is not an option on a machine whose whole
  // purpose is to keep the OS running through a suspend.
  //
  // Those two PCDs were DELETED on 2026-12-12.  Until then they stayed declared
  // (and the release build scripts and the OVMF rig asserted their values) even
  // though they gated nothing: after the "S3 with the hypervisor and all APs"
  // round this function read them only to print them, so a build with either
  // set FALSE behaved exactly like one with them TRUE.  A switch that cannot
  // turn a boot-critical feature off is not an option; it only lets a release
  // believe an untested S3 is "disabled".  The rig-only
  // PcdSse42HvS3WakeChainPorts still only ADDS the emulator's private port
  // channel (0x4FA..0x4FD); it cannot disable the FACS hook either.
  //
  // What actually decides whether S3 may sleep is SERVICEABILITY, below: with
  // no FACS, no park slot or no resume hook, S3Armed stays FALSE, \_S3 is
  // removed and an S3-typed SLP_EN write is dropped.  The gates only ever
  // chose between "the machine keeps running" and "the machine might sleep",
  // and that choice is made from evidence instead of a build flag.
  //
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3: unconditional arm (no S3 build switch exists), "
          "%lu vCPU(s); serviceability decides\n",
          (UINT64)NumCpus));
  if (NumCpus > 1) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3: multi-vCPU arm - every AP is parked before the "
            "sleep and re-parked on resume; real-hardware multi-vCPU resume "
            "remains UNVALIDATED\n"));
  }

  mS3Plan.NumCpus = NumCpus;
  //
  // The AMD-V backend has no boot-script dispatch to re-arm VMRUN, so the
  // FACS wake chain is its ONLY resume hook.  When that backend owns the
  // launch, take the wake-chain arming regardless of the PI protocol.
  //
  SvmBackend = S3SvmLaunchArmed ();
  if (SvmBackend) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3: the AMD-V backend owns the launch - using the FACS "
            "wake chain (the PI boot-script path cannot re-arm VMRUN)\n"));
  }
  //
  // Rig-only: model a firmware with no PI S3 stack (the legacy-BIOS board's
  // condition) while keeping OVMF's own S3 modules in the firmware.  The
  // shipped default is FALSE, so this changes no released behaviour; it is how
  // the FACS wake-chain branch - the branch the shipping board takes - is
  // measured in the emulator at all.
  //
  ForceWakeChain = (BOOLEAN)FeaturePcdGet (PcdSse42HvS3ForceWakeChain);
  if (ForceWakeChain && !SvmBackend) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3: RIG - PcdSse42HvS3ForceWakeChain=TRUE: treating this "
            "firmware as one with no PI S3 stack, so the FACS wake-chain branch "
            "is the resume mechanism measured\n"));
  }

  //
  // The firmware's S3 stack: without the save-state protocol there is
  // no boot script to hook, so the PI path is unavailable.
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
  if (!SvmBackend && !ForceWakeChain) {
    Status = gBS->LocateProtocol (
                    &gEfiS3SaveStateProtocolGuid,
                    NULL,
                    (VOID **)&mS3Plan.SaveState
                    );
  } else {
    //
    // Force the wake-chain branch below.  On AMD-V the stub replaces the
    // firmware's waking vector anyway, so a PI boot-script dispatch entry would
    // be a hook that never runs (and there is no VMRUN re-arm to put in it);
    // on the rig the whole point is to exercise the branch a firmware without
    // the PI stack takes.
    //
    mS3Plan.SaveState = NULL;
    Status            = EFI_NOT_FOUND;
  }
  if (EFI_ERROR (Status)) {
    //
    // No PI S3 stack: this is the LEGACY firmware case, and it is the second
    // arming mode rather than a refusal.  The driver owns the platform's wake
    // vector instead of the boot script (design section 4.1: "vector chain");
    // S3WakeChainPrepare() (called by DxeMain right after this) caches the FACS
    // and decides whether the chain is serviceable at all.
    //
    if (ForceWakeChain && !SvmBackend) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] S3: rig-forced wake chain - the PI resume path is not "
              "used even though this firmware publishes the protocol; trying the "
              "FACS wake chain\n"));
    } else {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] S3: no EFI_S3_SAVE_STATE_PROTOCOL (%r) - this firmware "
              "has no PI S3 boot-script stack, so the PI resume path cannot re-arm "
              "the hypervisor; trying the FACS wake chain instead\n", Status));
    }
    if (!FeaturePcdGet (PcdSse42HvS3WakeChain)) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] S3: wake chain DISABLED by PcdSse42HvS3WakeChain - "
              "S3 stays REFUSED and \\_S3 is removed\n"));
      return Status;
    }
    Status = S3WakeChainAllocate ();
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3: wake chain could not be prepared (%r) - S3 stays "
              "REFUSED and \\_S3 is removed\n", Status));
      return Status;
    }
    //
    // Park slots are needed on THIS path too, not only on the PI path: without
    // them S3PerformArmedSleep skips every AP (ParkSlotAddr == 0) and a 2-CPU
    // legacy resume comes back with only the BSP alive.  This was the measured
    // "S3 ENTRY: parking 1 AP(s)" / "S3 entry: 0/1 AP(s) parked" gap.
    //
    // v46 (audit B): a failure here REFUSES the arm.  The old code logged
    // "armed WITHOUT park slots" and kept going with S3NumCpus = N: the trap
    // then slept with N CPUs claimed and fewer parked, i.e. an un-parked AP was
    // still executing guest code when the chipset cut power, and the OS resumed
    // believing every CPU had returned.  Exactly the half-armed state the PI
    // path already refuses.  S3 stays disarmed, so \_S3 is removed and an
    // S3-typed SLP_EN write is dropped - the machine keeps running on every
    // CPU.
    //
    mS3Plan.PiPath = FALSE;
    if (!SvmBackend) {
      Status = S3AllocateParkSlots (MpServices, NumCpus, 0xFFFFF,
                                    mS3Plan.ParkPages, &mS3Plan.ApCount);
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] S3: legacy wake chain park slots unavailable (%r) - "
                "S3 stays REFUSED: refusing to arm a suspend with %lu CPU(s) "
                "claimed and fewer APs parked (an un-parked AP would keep running "
                "guest code through the power cut).  \\_S3 is removed\n",
                Status, (UINT64)NumCpus));
        mS3Plan.ApCount  = 0;
        mS3Plan.Enabled  = FALSE;
        return Status;
      }
      if (mS3Plan.ApCount + 1 != NumCpus) {
        //
        // Belt-and-braces: never publish a CPU count the park loop cannot honour.
        // S3AllocateParkSlots returns exactly NumCpus-1 on success today; a future
        // partial-allocation change must be refused here, not slept through.
        //
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] S3: legacy wake chain has %lu/%lu AP park slot(s) - "
                "S3 stays REFUSED (a partial park cannot be slept through)\n",
                (UINT64)mS3Plan.ApCount, (UINT64)(NumCpus - 1)));
        mS3Plan.Enabled = FALSE;
        return EFI_DEVICE_ERROR;
      }
    } else {
      //
      // The AMD-V park has its own stub page, parameter table and per-AP
      // status pages (hw/svm/SvmAp.c), all allocated and parked at
      // ExitBootServices.  There is no VMX park VMCS to build here, and
      // S3BuildParkVmcs executes VMX instructions - forbidden on this backend.
      // The AP count is the one the SVM park has already proven (all machine
      // CPUs), and the wake entry re-runs that park before it VMRUNs the OS
      // vector, so the count is still a hard requirement rather than a wish.
      //
      mS3Plan.ApCount = 0;
      if (!S3SvmParkReady (NumCpus)) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] S3: the AMD-V AP park is not ready for %lu CPU(s) - "
                "S3 stays REFUSED (an un-parked AP must never race the power "
                "cut, and the resume must be able to re-park every one)\n",
                (UINT64)NumCpus));
        mS3Plan.Enabled = FALSE;
        return EFI_UNSUPPORTED;
      }
    }
    for (i = 0; i < NumCpus; i++) {
      gVmxContext[i].S3WakeChain      = TRUE;
      gVmxContext[i].S3WakePagePhys   = (UINT64)mS3WakePage;
      gVmxContext[i].S3WakePml4Phys   = SvmBackend ? (UINT64)S3SvmIdentityPml4 ()
                                                   : gVmxHostBlock.Pml4Phys;
      gVmxContext[i].S3WakePdpt32Phys = (UINT64)mS3WakePdpt32;
      gVmxContext[i].Present          = TRUE;
    }
    gVmxContext[0].S3NumCpus = (UINT32)NumCpus;
    S3PublishArmState ();
    mS3Plan.Enabled = TRUE;
    //
    // The AMD-V exit path runs from a relocated copy made BEFORE this function,
    // so it needs the arm state published into that copy now.  No-op on VT-x.
    //
    S3SvmSyncArmState ();
    return EFI_SUCCESS;
  }

  //
  // PI path: park page + one park slot/park VMCS per AP (shared with the
  // legacy wake-chain path - see S3AllocateParkSlots).  A failure here still
  // disarms S3 exactly as before: the PI resume is only safe when every AP can
  // be parked, because the boot-script dispatch cannot run before the OS owns
  // the machine and a half-armed state would resume on bare metal.
  //
  // 0x9EFFF, not 1 MiB: OVMF's PEI MP library takes the HIGHEST free page below
  // 1 MiB as its AP wakeup buffer when the S3 resume re-runs PEI, and that page
  // is invisible to it (a DXE EfiReservedMemoryType page is not in the PEI HOB
  // allocation list).  With the park page at 0x9F000 the firmware's buffer
  // landed on it and the AP's re-park SIPI ran firmware code (measured:
  // `CPU1 failed to report alive state`, then the fail-closed AP containment
  // halted the BSP).  Staying one page below the top makes the firmware pick
  // 0x9F000 and leaves the park page alone; S3RepublishParkSlots still rewrites
  // it as belt-and-braces.  The legacy chain keeps 1 MiB (its firmware has no
  // PI PEI phase to re-run, and its proven address there is 0x9E000 anyway
  // because the wake page takes 0x9F000).
  //
  mS3Plan.PiPath = TRUE;
  //
  // THE TOP PAGE BELOW 1 MiB IS A BATTLEFIELD, so reserve it for the FIRMWARE
  // and keep the hypervisor's own pages below it.
  //
  // Three different things want the highest free page <= 1 MiB on this path:
  //
  //   * OVMF's S3-resume PEI: PeiMpLib's GetWakeupBuffer() takes the highest
  //     free page below 1 MiB for its AP wakeup buffer, and a DXE
  //     EfiReservedMemoryType page is invisible to it (not in the PEI HOB
  //     allocation list) - so it WILL use 0x9F000;
  //   * the OS: Linux's reserve_real_mode() puts its SIPI trampoline in the
  //     highest free page below 1 MiB that the firmware's memory map says is
  //     unavailable-free - i.e. the same page, unless it is reserved;
  //   * this driver's AP park page, which the re-park SIPI executes.
  //
  // Measured with the park page at 0x9F000: the firmware overwrote the stub and
  // the AP ran firmware code (`CPU1 failed to report alive state`, fail-closed AP
  // containment halting the BSP).  Measured with the park page at 0x9E000 and
  // 0x9F000 left free: the firmware overwrote the KERNEL's trampoline, with the
  // same AP symptom - the OS cannot come back.
  //
  // Reserving 0x9F000 as a dummy EfiReservedMemoryType page before the OS boots
  // settles it: the firmware may clobber it (nothing of ours lives there), the
  // kernel's trampoline lands lower (exactly what the legacy chain already
  // does: its wake page occupies 0x9F000, and its kernel trampoline is at
  // 0x98000), and the park page is allocated one page below the top
  // (S3AllocateParkSlots(0x9EFFF)) where no firmware wakeup buffer goes.
  //
  {
    EFI_PHYSICAL_ADDRESS  GuardPage = 0xFFFFF;

    Status = gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType, 1,
                                 &GuardPage);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3: cannot reserve the top page below 1 MiB (%r) - S3 "
              "stays REFUSED rather than arm a resume whose firmware wakeup "
              "buffer and the OS trampoline race for it\n", Status));
      return Status;
    }
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3 park: reserved dummy page 0x%lx (top page below 1 MiB) "
            "so the firmware's S3 wakeup buffer and the OS's SIPI trampoline "
            "cannot land on the AP park page or on each other\n",
            (UINT64)GuardPage));
  }
  Status = S3AllocateParkSlots (MpServices, NumCpus, 0x9EFFF,
                                mS3Plan.ParkPages, &mS3Plan.ApCount);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  gVmxContext[0].S3NumCpus = (UINT32)NumCpus;
  mS3Plan.Enabled = TRUE;
  return EFI_SUCCESS;
}

/**
  Prepare S3 from the AMD-V gate, which returns from the driver entry before the
  shared preparation site runs.

  The gate has already armed the deferred launch (so S3SvmLaunchArmed() is TRUE
  and the wake chain is the right arm mode); this locates MP services and calls
  the SAME S3ResumePrepare the VT-x path uses, so both backends decide
  serviceability with one implementation.  A failure is reported and leaves S3
  disarmed: SvmS3GuestFinalize applies the ACPI policy from that state and
  removes \_S3.

  @retval EFI_SUCCESS      the wake chain is prepared (FACS cached later).
  @retval other            S3 stays disarmed.
**/
EFI_STATUS
S3ResumePrepareForSvm (
  VOID
  )
{
  EFI_MP_SERVICES_PROTOCOL  *MpServices = NULL;
  EFI_STATUS                 Status;
  UINTN                      NumCpus = 1;
  UINTN                      Enabled = 1;

  Status = gBS->LocateProtocol (
                  &gEfiMpServiceProtocolGuid,
                  NULL,
                  (VOID **)&MpServices
                  );
  if (EFI_ERROR (Status) || (MpServices == NULL)) {
    MpServices = NULL;
    NumCpus    = 1;
  } else {
    Status = MpServices->GetNumberOfProcessors (MpServices, &NumCpus, &Enabled);
    if (EFI_ERROR (Status) || (NumCpus == 0)) {
      NumCpus = 1;
    }
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3-SVM: preparing the FACS wake chain from the AMD-V gate "
          "(%lu CPU(s), %a MP services)\n",
          (UINT64)NumCpus, (MpServices != NULL) ? "with" : "without"));

  Status = S3ResumePrepare (MpServices, NumCpus);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3-SVM: S3ResumePrepare failed (%r) - S3 stays "
            "DISARMED\n", Status));
    return Status;
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3-SVM: wake chain prepared - page 0x%lx, %lu CPU(s); the "
          "FACS is cached at ReadyToBoot and published into the relocated "
          "copy\n", (UINT64)mS3WakePage, (UINT64)mS3Plan.NumCpus));
  return EFI_SUCCESS;
}

/**
  Phase 2 (inside the root-mode window, after VmxInitialize; VMX instructions
  only, no boot services): build the park VMCSes and publish the legacy
  wake-chain fields.  The PI path arms only in S3ResumeFinish, after the
  boot-script dispatch entry has actually been written.
**/
VOID
S3ResumeArm (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       i;

  if (!mS3Plan.Enabled) {
    return;
  }

  Status = S3BuildParkVmcs (mS3Plan.NumCpus, mS3Plan.ParkPages,
                            mS3Plan.ApCount);
  if (EFI_ERROR (Status)) {
    if (mS3Plan.PiPath) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3: park VMCS build failed inside the launch window "
              "(%r) - S3 stays REFUSED (boot continues)\n", Status));
      return;
    }
    //
    // v46 (audit B): the legacy path must be fail-closed too.  It used to log
    // "armed WITHOUT park slots", clear ApCount and FALL THROUGH to the arming
    // loop below, which set S3Armed and published S3NumCpus = every CPU.  The
    // park loop in S3PerformArmedSleep then skips the APs with no slot and
    // sleeps anyway - an un-parked AP is still running guest code through the
    // power cut.  Refuse the arm instead.
    //
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3: park VMCS build failed inside the launch window (%r) "
            "- S3 stays REFUSED: refusing to arm a wake chain with fewer parked "
            "APs than the published CPU count (boot continues)\n", Status));
    mS3Plan.ApCount = 0;
    mS3Plan.Enabled = FALSE;
    return;
  }

  if (!mS3Plan.PiPath && (mS3Plan.ApCount + 1 != mS3Plan.NumCpus)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3: %lu/%lu AP park slot(s) before arming - S3 stays "
            "REFUSED (never arm a count the park loop cannot honour)\n",
            (UINT64)mS3Plan.ApCount, (UINT64)(mS3Plan.NumCpus - 1)));
    mS3Plan.Enabled = FALSE;
    return;
  }

  if (mS3Plan.PiPath) {
    //
    // The dispatch registration is a firmware protocol call (boot script
    // library: allocates) and must not run at TPL_HIGH; it was done at driver
    // entry by S3ResumeRegisterDispatch, while boot services were fully usable
    // (it cannot run at ExitBootServices - the memory map is already
    // terminated there).  If that registration failed, there is no resume hook:
    // arming S3 would resume the OS on bare metal, so refuse the arm here.
    //
    if (!mS3Plan.DispatchOk) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3: PI path has no registered dispatch entry - S3 "
              "stays REFUSED (a resume would not re-arm the hypervisor)\n"));
      mS3Plan.Enabled = FALSE;
      return;
    }
    mS3Plan.ArmOk = TRUE;
    //
    // Publish the park addresses S3BuildParkVmcs just wrote into the ORIGINAL
    // context array.  Every VM exit after the launch runs from the relocated
    // copy, and the AP's park path (HandleInit -> ParkRequested/ParkFlagAddr,
    // S3PerformArmedSleep -> ParkSlotAddr) reads those fields from the copy.
    // Leaving them unpublished made the copy-sync gate refuse the deferred
    // launch on the 2-vCPU S3 arm:
    //   COPY-SYNC DRIFT: cpu1 ParkVmcsPhys/ParkSlotAddr/ParkFlagAddr differ
    //     (original 0x3EB84000/0x9F000/0x9F110, copy 0x0)
    // The legacy wake-chain branch below publishes at the same point; the PI
    // branch deferred the whole publish to S3ResumeFinish, which runs only
    // AFTER the launch - too late for the gate (and for any AP exit in the
    // launch window).  S3Armed stays FALSE here and is still published by
    // S3ResumeFinish after VMLAUNCH, so the guest cannot observe a half-armed
    // state; only the park addresses this function owns are made visible.
    //
    S3PublishArmState ();
    return;
  }

  //
  // LEGACY wake-chain path: everything the SLP_EN trap needs is now published
  // (wake page, identity PML4/PDPT, park slots).  S3Armed becomes visible
  // exactly here - after the last failure point - so a half-armed machine is
  // never offered S3.
  //
  for (i = 0; i < mS3Plan.NumCpus; i++) {
    gVmxContext[i].S3WakeChain      = TRUE;
    gVmxContext[i].S3Armed          = TRUE;
    gVmxContext[i].S3WakePagePhys   = (UINT64)mS3WakePage;
    gVmxContext[i].S3WakePml4Phys   = gVmxHostBlock.Pml4Phys;
    gVmxContext[i].S3WakePdpt32Phys = (UINT64)mS3WakePdpt32;
    gVmxContext[i].Present          = TRUE;
  }
  gVmxContext[0].S3NumCpus = (UINT32)mS3Plan.NumCpus;
  S3PublishArmState ();
  mS3Plan.ArmOk = TRUE;

  DEBUG ((SSE42HV_DEBUG_MILESTONE,
          "[Sse42Hv] S3 ARMED (wake chain): no PI S3 stack, so the driver owns "
          "the FACS wake vector; stub page 0x%lx, %lu CPU(s).  S3WakeChain "
          "engages only on this (legacy) path - a firmware with the PI stack "
          "keeps the boot-script resume\n",
          (UINT64)mS3WakePage, (UINT64)mS3Plan.NumCpus));
  //
  // H-2: make the real-hardware caveat visible in every log that arms S3 on
  // a part that lacks the WAIT_FOR_SIPI activity state.  DEBUG_ERROR because
  // the firmware mask (0x80400040) filters DEBUG_WARN.  See
  // docs/S3_REAL_HARDWARE_UNVALIDATED.md - this is not a claim that the
  // cycle works there.
  //
  if (!gVmxHostBlock.VmxMiscWaitForSipiHw) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 WARNING: IA32_VMX_MISC bit 8 = 0 (no WAIT_FOR_SIPI "
            "activity state) - multi-vCPU S3 resume is UNVALIDATED on this "
            "hardware; APs park in the HLT fallback and the wake path may not "
            "re-launch them.  See docs/S3_REAL_HARDWARE_UNVALIDATED.md\n"));
  }
}

/**
  Phase 2b (boot services allowed, NO VMX instructions and no S3Armed
  publication): register the PI boot-script dispatch entry.

  WHY THIS IS SPLIT FROM S3ResumeArm AND S3ResumeFinish
  -----------------------------------------------------
  v0.57 deferred the BSP VMLAUNCH to ExitBootServices, so S3ResumeArm (park
  VMCS build) can no longer run at driver entry: it must run just before the
  launch, in the same VMX-root window.  The PI dispatch registration, however,
  is a firmware boot-script Write that may allocate, and by ExitBootServices
  the memory map is terminated (EDK2 CoreExitBootServices calls
  CoreTerminateMemoryMap BEFORE the notifications), so it cannot run there.
  It is therefore registered HERE, at driver entry, while boot services are
  fully usable and before the firmware locks/saves its boot script at
  ReadyToBoot.  That is safe even though the park VMCSes do not exist yet:
  the dispatch opcode only runs on an S3 RESUME, and S3 cannot happen unless
  S3Armed is set - which S3ResumeArm/S3ResumeFinish do after the park build
  succeeded.  A failed arm therefore leaves a registered dispatch that is
  never reached, not an armed wake path.
**/
VOID
S3ResumeRegisterDispatch (
  VOID
  )
{
  EFI_STATUS  Status;

  if (!mS3Plan.Enabled || !mS3Plan.PiPath || mS3Plan.DispatchOk) {
    return;
  }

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
  // Docs/CHANGES_v0.24.1.md -10 for the full diagnosis.
  //
  Status = mS3Plan.SaveState->Write (
                                 mS3Plan.SaveState,
                                 EFI_BOOT_SCRIPT_DISPATCH_OPCODE,
                                 (EFI_PHYSICAL_ADDRESS)(UINTN)VmxHostCopyOf ((VOID *)S3VmxReArm)
                                 );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3: dispatch registration failed: %r - S3 stays "
            "REFUSED\n", Status));
    return;
  }

  mS3Plan.DispatchOk = TRUE;
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3: PI dispatch hook registered at 0x%lx (entry time; "
          "park VMCS build follows in the launch window)\n",
          (UINT64)(UINTN)VmxHostCopyOf ((VOID *)S3VmxReArm)));
}

/**
  True when an S3 arm plan exists and is still viable.  The ReadyToBoot
  callback uses this to decide whether the disarmed-ACPI policy can be applied
  there: when a plan is pending, S3Armed is not final until the deferred
  launch has run S3ResumeArm, so renaming \_S3 at ReadyToBoot would disarm a
  build that is about to arm (the Clover/OVMF s3test rigs).
**/
BOOLEAN
S3ResumePlanEnabled (
  VOID
  )
{
  return mS3Plan.Enabled;
}

/**
  True when S3 WILL be armed once the launch completes: the legacy path has
  already published S3Armed in S3ResumeArm, the PI path only publishes it in
  S3ResumeFinish but its arm is decided (ArmOk + registered dispatch).
**/
BOOLEAN
S3ResumeWillBeArmed (
  VOID
  )
{
  if (!mS3Plan.Enabled) {
    return FALSE;
  }
  if (mS3Plan.PiPath) {
    return (BOOLEAN)(mS3Plan.ArmOk && mS3Plan.DispatchOk);
  }
  return (BOOLEAN)(gVmxContext[0].S3Armed != FALSE);
}

/**
  Phase 3 (guest mode, after VMLAUNCH and RestoreTPL): make the armed state
  visible.  On the legacy path S3ResumeArm already did that (no-op here); on
  the PI path this is where S3Armed is published, after the dispatch entry was
  registered at entry and the park VMCSes built in the launch window.
**/
VOID
S3ResumeFinish (
  VOID
  )
{
  UINTN       i;

  if (!mS3Plan.Enabled || !mS3Plan.ArmOk || !mS3Plan.PiPath) {
    return;
  }

  //
  // Everything is in place - NOW mark every CPU armed.  The S3-entry
  // path in HandleIoInstruction checks this flag to decide between the
  // real sleep (armed, re-armed at resume by the dispatch registered at
  // entry) and the v0.18.0 refusal.
  //
  for (i = 0; i < mS3Plan.NumCpus; i++) {
    gVmxContext[i].S3Armed = TRUE;
  }

  //
  // Make sure the copy's gVmxContext sees the S3 fields before launch.
  //
  // V32/B2: field-wise, NOT VmxHostSyncState().  The APs are already live, so
  // their exits update the RELOCATED copies of WaitForSipi/SipiPark/ApState/
  // SelfStartPhase, and a whole-context copy from the original image would
  // rewind that state machine under them.  This publishes exactly the
  // S3/armed fields this function owns.
  //
  S3PublishArmState ();

  DEBUG ((SSE42HV_DEBUG_MILESTONE,
          "[Sse42Hv] S3 ARMED: dispatch hook at 0x%lx, park "
          "page 0x%lx, %lu AP slot(s), %lu CPU(s)\n",
          (UINT64)(UINTN)VmxHostCopyOf ((VOID *)S3VmxReArm),
          (UINT64)((mS3Plan.ApCount != 0) ? mS3Plan.ParkPages[0] : 0),
          (UINT64)mS3Plan.ApCount, (UINT64)mS3Plan.NumCpus));

  //
  // H-2: same caveat as the wake-chain arm path above - DEBUG_ERROR because
  // the firmware mask (0x80400040) filters DEBUG_WARN.  See
  // docs/S3_REAL_HARDWARE_UNVALIDATED.md.
  //
  if (!gVmxHostBlock.VmxMiscWaitForSipiHw) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 WARNING: IA32_VMX_MISC bit 8 = 0 (no WAIT_FOR_SIPI "
            "activity state) - multi-vCPU S3 resume is UNVALIDATED on this "
            "hardware; APs park in the HLT fallback and the wake path may not "
            "re-launch them.  See docs/S3_REAL_HARDWARE_UNVALIDATED.md\n"));
  }
}

//
/**
  Record a permanent, loud marker when the S3 re-arm fails and STOP.

  Audit-1 F14 (v41) recorded the failure and deliberately kept resuming: the
  next instruction the OS executed under the retained CPUID promises would be
  emulated, #UD on bare metal, and the machine would crash anyway.  v53 (audit
  F-07) makes the failure fail-CLOSED instead: a resumed OS with no hypervisor
  is a silent split-brain state, so after writing the marker the CPU halts and
  the platform must be reset.  The marker is still written first because it
  lives in reserved RAM and survives that reset - a later dump or the next boot
  can see exactly where the re-arm stopped.

  @param[in] Ctx     BSP context (its S3WakePagePhys names the wake block).
  @param[in] Step    1=FEATURE_CONTROL, 2=VMXON, 3=VMCLEAR, 4=VMPTRLD,
                     5=BSP launch, 6=AP re-arm shortfall.
  @param[in] Detail  The error/status value the failing step returned.
**/
STATIC
VOID
S3MarkRearmFailure (
  IN VMX_CPU_CONTEXT  *Ctx,
  IN UINT32            Step,
  IN UINT64            Detail
  )
{
  if ((Ctx != NULL) && (Ctx->S3WakePagePhys != 0)) {
    *(volatile UINT64 *)(UINTN)(Ctx->S3WakePagePhys + S3_WAKE_BLOCK_OFF +
                                S3_WB_REARM_FAIL) =
      S3_REARM_FAIL_MAGIC | ((UINT64)(Step & 0xFFFF) << 16) |
      (Detail & 0xFFFF);
  }
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] S3-REARM-FAIL step=%u detail=0x%lx - refusing to resume "
          "bare; halting (fail-closed, marker in the S3 wake block at +0x%x)\n",
          Step, Detail, S3_WAKE_BLOCK_OFF + S3_WB_REARM_FAIL));
  Sse42HvPanicFatalBoot (Sse42HvPanicPathS3WakeFailure, 0xE8, Step);
  CpuDeadLoop ();
}



VOID
S3VmxReArm (
  VOID
  )
{
  VMX_CPU_CONTEXT  *Ctx;
  UINT64            FeatureCtl;
  UINTN             ApicBase;
  UINT32            Err;
  EFI_STATUS        Status;

  Ctx = &gVmxContext[0];

  //
  // A previous resume left the VT-x wake-guest bookkeeping set: WakeGuestMode
  // (and the real-mode / VM86 phase flags) survive the resumed guest, and
  // nothing clears them before the NEXT resume.  The PI 16-bit FACS transfer
  // is recognised in the CR0 handler only while S3WakeTransferArmed is set AND
  // WakeGuestMode is clear (VmxExit.c, HandleCrAccess); with the stale flag the
  // second resume's AsmTransferControl would take the "OS wake code goes back
  // to real mode" branch (VmxEnterWakeVm86) instead of the ring-0 real-mode
  // view, its rdmsr/wrmsr/mov cr4 would #GP as CPL-3 VM86 code and the wake
  // would stall.  This is the start of a new resume: clear them before
  // S3WakeTransferArmed is armed below.
  //
  Ctx->WakeGuestMode = FALSE;
  Ctx->WakeRealMode  = FALSE;
  Ctx->WakeVm86Phase = FALSE;

  //
  // The S3 hardware reset cleared the UART (Bochs) or left it in an
  // unknown state; re-initialise before logging anything.
  //
  SerialPortInitialize ();
  DEBUG ((DEBUG_INFO,
          "\n[Sse42Hv] S3 RESUME: boot-script dispatch - re-arming the "
          "hypervisor\n"));

  //
  // The S3 reset reset XCR0 on every core, but the per-CPU shadow is RAM and
  // survived the sleep with the guest's pre-sleep value.  Reset it before the
  // BSP is relaunched (and before the APs are INITed), so the resumed guest
  // reads the architectural 0x1 from XGETBV until it re-enables SSE state.
  //
  {
    UINTN  Cpu;

    XsaveResetCpu (0);                    // the BSP always comes back here
    for (Cpu = 1; Cpu < Ctx->S3NumCpus && Cpu < SSE42HV_MAX_VCPU; Cpu++) {
      XsaveResetCpu (Cpu);
    }
  }

  //
  // IA32_FEATURE_CONTROL: an S3 CPU reset clears it on some machines
  // (Bochs/QEMU).  If unlocked, lock it with VMX-outside-SMX enabled;
  // if locked without VMX we cannot re-arm.  v53 (audit F-07) made this
  // fail-CLOSED: S3MarkRearmFailure writes the permanent marker and halts.
  // (The pre-v53 comment here said "log and let the resume continue bare";
  // the code has not done that since F-07 - a resumed OS with the
  // hypervisor's CPUID promises and no hypervisor is a silent split-brain.)
  //
  FeatureCtl = AsmReadMsr64 (MSR_IA32_FEATURE_CONTROL);
  if ((FeatureCtl & 1) == 0) {
    AsmWriteMsr64 (MSR_IA32_FEATURE_CONTROL, FeatureCtl | 1 | 4);
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3 resume: IA32_FEATURE_CONTROL re-locked with "
            "VMX-outside-SMX\n"));
  } else if ((FeatureCtl & 4) == 0) {
    S3MarkRearmFailure (Ctx, 1, FeatureCtl);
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
    S3MarkRearmFailure (Ctx, 2, Err);
    return;
  }

  //
  // APs: INIT-SIPI-SIPI every AP to its park stub, after rebuilding the
  // cold-boot launch state.  The S3 reset put each AP back in WAIT_FOR_SIPI
  // with VMX off, so the park stub itself now re-creates the VMX environment
  // (see the template at the top of this file); the shared helper also resets
  // the stale ApState so the OS's later INIT-SIPI-SIPI can launch the CPU.
  //
  ApicBase = (UINTN)(AsmReadMsr64 (MSR_IA32_APIC_BASE) & ~(UINT64)0xFFF);
  {
    UINTN  Parked   = S3ReArmApsForOs (ApicBase, Ctx->S3NumCpus, "S3 resume");
    UINTN  Expected = (Ctx->S3NumCpus > 1) ? (Ctx->S3NumCpus - 1) : 0;

    //
    // v53 (audit F-07): see S3WakeEnter.  Resuming the BSP while an AP
    // stayed outside VMX hands the OS a CPU that runs bare metal.
    //
    if (Parked != Expected) {
      S3MarkRearmFailure (Ctx, 6, ((UINT64)Parked << 32) | Expected);
      CpuDeadLoop ();
    }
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
    S3MarkRearmFailure (Ctx, 3, Err);
    return;
  }

  Err = AsmVmptrld (Ctx->VmcsPhys);
  if (Err != 0) {
    S3MarkRearmFailure (Ctx, 4, Err);
    return;
  }

  //
  // RE-ARM THE BSP VMCS HOST STATE AND CONTROLS as well: the preserved VMCS
  // carries whatever the guest that requested the sleep left in it, and on the
  // second/third cycle that guest is not the OS but the VM86 wake guest the
  // previous resume ran at the OS vector (the synthetic VT-x S3 arms).  That
  // phase clears the IA-32e VM-entry control, re-arms the EFER MSR-load list
  // with EFER=0, leaves #GP intercepting / VM86 interrupt exiting armed, and
  // leaves the PG=0 shadow-paging illusion armed (VmxSetupWakeVm86Guest,
  // VmxEnterWakeReal).  VmxSetupVmcsGuest builds the 64-bit firmware context
  // (CS.L=1, 64-bit RIP/RSP, real CR0.PG=1) from the live environment but does
  // not touch the controls, so the second resume's VM entry failed reason=33
  // (InvalidGuestState) field=7 at the 64-bit RIP: the entry control still said
  // "not IA-32e" (measured: 3-cycle synthetic VT-x PI arm; the first resume
  // worked because the pre-sleep guest was 64-bit).  Rebuild host state +
  // controls exactly like the park VMCS rebuild does, with the guest EFER
  // shadow taken from the live firmware EFER - the environment being relaunched
  // - so the EFER MSR-load list matches the 0x13FB entry control.  The relaunch
  // is a normal 64-bit context whose guest-visible paging is the real paging,
  // so the PG=0 illusion is dropped too: with ShadowPaging still set the EFER
  // MSR-load list carries LME=0 while the guest CR0.PG=1, and VM entry then
  // fails reason=34 (MsrLoading) at the EFER entry (Bochs SetEFER: "attempt to
  // change LME when CR0.PG=1"; measured on the 952a94b PI wake 2, qual=1).
  //
  Ctx->GuestEfer    = AsmReadMsr64 (MSR_IA32_EFER);
  Ctx->ShadowPaging = FALSE;
  Ctx->ShadowCr3    = 0;
  Status = VmxSetupVmcsHost (Ctx);
  if (!EFI_ERROR (Status)) {
    Status = VmxSetupVmcsControls (Ctx);
  }
  if (EFI_ERROR (Status)) {
    S3MarkRearmFailure (Ctx, 7, (UINT64)Status);
    return;
  }

  Status = AsmVmxLaunchTrampoline (0);
  if (EFI_ERROR (Status)) {
    S3MarkRearmFailure (Ctx, 5, (UINT64)Status);
    return;
  }

  //
  // PI S3: ARM THE 16-BIT TRANSFER DETECTION, now that we are the guest.
  //
  // BootScriptExecutorDxe is the next thing to run and it ends this resume with
  // ONE transfer, chosen from the FACS it was handed:
  //
  //   * Facs->FirmwareWakingVector (32-bit field 0x0C, X_FWV == 0):
  //     AsmTransferControl.  It clears CR0.PE and then executes
  //     `mov ecx,0xC0000080 / rdmsr / ... / wrmsr` and `mov cr4` in what is
  //     architecturally RING-0 REAL MODE, then far-jumps to the OS's 16-bit
  //     wake vector.  A real kernel that publishes only FWV (Linux does)
  //     always takes this path on PI firmware.
  //   * X_FirmwareWakingVector (or the 64-bit FACS fields): AsmDisablePaging64
  //     / SwitchStack, which keep PE=1.
  //
  // The first CR0 write after this point is therefore the transfer, and if it
  // clears PE it is the 16-bit one: HandleCrAccess routes exactly that write to
  // the ring-0 real-mode view (VmxEnterWakeReal) instead of turning it into a
  // CPL-3 VM86 guest.  The flag is consumed by that first CR0 write either way
  // (a PE=1 write means this resume took a 32/64-bit vector, so no 16-bit
  // transfer follows and the flag must not outlive it).
  //
  Ctx->S3WakeTransferArmed = TRUE;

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
// SLP_EN value to PM1a_CNT and S3 is ARMED (S3ResumeArm succeeded before the
// launch and, on the PI path, S3ResumeFinish registered the boot-script
// dispatch hook that will re-arm the hypervisor on resume).
//
//   Pm1aPort   FADT PM1a_CNT I/O port
//   SlpValue   the exact 16-bit value the guest wrote (SLP_TYP | SLP_EN)
//
// Steps (run in VMX root on the BSP, the CPU that took the I/O exit):
//
//   1. Park every AP.  The S3 resume path uses the same park stubs that
//      S3ResumePrepare pre-built below 1 MiB; here we re-purpose them on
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
// On the WAKE-CHAIN path (legacy firmware, no PI S3 stack) step 0 is:
//
//   0. Read the OS's published FACS waking vector, decide whether it can be
//      serviced at all, and publish OUR stub into the FACS (+ the rig's port
//      hook).  If nothing serviceable was published the function returns TRUE
//      WITHOUT sleeping: the caller drops the write and resumes the guest,
//      which is exactly today's "disarmed S3" behaviour.  Sleeping into a wake
//      vector we cannot service would turn a refused suspend into a dead
//      machine.
//
// If we DO return after a successful publish (the platform did not suspend -
// a misconfigured FADT or a wrong SLP_TYP), halt so the OS does not run on bare
// metal where every emulated instruction would #UD.
//
// Note: this function executes from the relocated image copy (it is
// called from HandleIoInstruction, which the relocated VMCS HOST_RIP
// lands in after ExitBootServices).  It uses only raw port I/O, MMIO
// to the local APIC, and CR/MSR access - no UEFI boot services.
// ---------------------------------------------------------------------------
//
BOOLEAN
S3PerformArmedSleep (
  IN UINT16  Pm1aPort,
  IN UINT16  SlpValue
  )
{
  VMX_CPU_CONTEXT  *Ctx;
  UINTN             ApicBase;
  UINTN             i;
  UINTN             Parked;
  UINTN             Expected;
  UINTN             Failed;
  UINTN             Spin;
  UINT64            Deadline;

  Ctx = &gVmxContext[0];
  ApicBase = (UINTN)(AsmReadMsr64 (MSR_IA32_APIC_BASE) & ~(UINT64)0xFFF);

  //
  // Step 0 (wake-chain mode only): record the OS vector in the wake block and
  // publish the stub.  This MUST happen before any AP is parked and before the
  // BSP's VMX teardown: it is the last moment at which the FACS can still be
  // read from the relocated image, and the park/publish/teardown order is what
  // the S3 path already relies on.
  //
  if (Ctx->S3WakeChain) {
    if (!S3WakeChainPublish ()) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3 ENTRY: wake chain refused (see above) - dropping the "
              "SLP_EN write and resuming the guest instead of sleeping into an "
              "unserviceable wake vector\n"));
      return TRUE;                 // caller drops the write + resumes
    }
  }

  DEBUG ((SSE42HV_DEBUG_MILESTONE,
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
  Expected = 0;
  Failed = 0;
  for (i = 1; i < Ctx->S3NumCpus && i < SSE42HV_MAX_VCPU; i++) {
    //
    // v48 (audit M-02): the park set is decided up front.  An AP that has no
    // park slot/flag (or no local APIC) cannot be parked, and sleeping anyway
    // would leave it running guest code while the BSP powers the platform
    // down - the exact race the function's header promises to prevent.  Count
    // it, and do not touch any AP if the configuration is already incomplete.
    //
    if (ApicBase == 0 ||
        gVmxContext[i].ParkSlotAddr == 0 ||
        gVmxContext[i].ParkFlagAddr == 0) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3 entry: AP %lu (APIC %u) has no usable park slot "
              "(apic=0x%lx slot=0x%lx flag=0x%lx) - S3 must not proceed\n",
              (UINT64)i, gVmxContext[i].ApicId, (UINT64)ApicBase,
              (UINT64)gVmxContext[i].ParkSlotAddr,
              (UINT64)gVmxContext[i].ParkFlagAddr));
      Failed++;
      continue;
    }
    Expected++;

    //
    // Already in the S3 WAIT_FOR_SIPI park?  S3ReArmApsForOs (the previous
    // resume) leaves every AP in the park VMCS with the WAIT_FOR_SIPI activity
    // state and SipiPark/WaitForSipi set, ApState == 0.  Such an AP executes
    // nothing; an INIT is absorbed there and a SIPI arrives as a reason-4 exit
    // that HandleSipi turns into a *trampoline launch* at the park-slot vector.
    // Sending either would run the park stub as a VM86 guest (measured on the
    // 3-cycle synthetic VT-x arms: cycle 2's fallback SIPI launched the stub at
    // 0x9E000, its VMLAUNCH failed reason=33 and the AP state was left corrupt,
    // so the next resume's park VMLAUNCH failed reason=34 as well).  The AP is
    // already halted under VMX: count it parked, publish the park flag and
    // power down with it stopped.  An AP the OS had started and INIT-ed has
    // SipiPark clear (HandleSipi clears it at launch), so it still takes the
    // INIT-exit path below.
    //
    if (gVmxContext[i].SipiPark && gVmxContext[i].WaitForSipi &&
        (gVmxContext[i].ApState == 0) && !gVmxContext[i].ParkRequested) {
      *(volatile UINT8 *)(UINTN)gVmxContext[i].ParkFlagAddr = 1;
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] S3 entry: AP %lu already in the WAIT_FOR_SIPI park - "
              "counted parked without an IPI\n", (UINT64)i));
      Parked++;
      continue;
    }

    //
    // Request the park and clear the flag before the INIT (see the resume
    // path - the INIT-exit handler parks the AP without needing a SIPI).
    //
    gVmxContext[i].ParkRequested = TRUE;
    *(volatile UINT8 *)(UINTN)gVmxContext[i].ParkFlagAddr = 0;
    if (!LapicSendIpi (ApicBase, gVmxContext[i].ApicId, IPI_INIT)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3 entry: INIT IPI to AP %lu (APIC %u) stuck\n",
              (UINT64)i, gVmxContext[i].ApicId));
      Failed++;
      continue;
    }

    //
    // Poll briefly for the INIT-exit park (sets the flag + HLT).  If it
    // succeeded, skip the SIPIs (the interpreter cannot run the 0F-prefixed
    // park stub).  v48 (audit F-11): time-bounded, not iteration-bounded.
    //
    Deadline = AsmReadTsc () + Sse42HvTscMsToTicks (5);
    for (Spin = 0; Spin < 1000000; Spin++) {
      if (*(volatile UINT8 *)(UINTN)gVmxContext[i].ParkFlagAddr != 0) {
        break;
      }
      if ((INT64)(AsmReadTsc () - Deadline) >= 0) {
        break;
      }
      CpuPause ();
    }
    if (*(volatile UINT8 *)(UINTN)gVmxContext[i].ParkFlagAddr != 0) {
      Parked++;
      gVmxContext[i].ParkRequested = FALSE;
      continue;
    }

    if (!LapicSendIpi (ApicBase, gVmxContext[i].ApicId,
                       IPI_SIPI (gVmxContext[i].ParkSlotAddr >> 12))) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3 entry: SIPI to AP %lu (APIC %u) stuck\n",
              (UINT64)i, gVmxContext[i].ApicId));
      Failed++;
      continue;
    }
    Deadline = AsmReadTsc () + Sse42HvTscMsToTicks (20);
    for (Spin = 0; Spin < 40000000; Spin++) {
      if (*(volatile UINT8 *)(UINTN)gVmxContext[i].ParkFlagAddr != 0) {
        break;
      }
      if ((INT64)(AsmReadTsc () - Deadline) >= 0) {
        break;
      }
      CpuPause ();
    }
    if (*(volatile UINT8 *)(UINTN)gVmxContext[i].ParkFlagAddr != 0) {
      Parked++;
      gVmxContext[i].ParkRequested = FALSE;
    } else {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3 entry: AP %lu (APIC %u) did not park\n",
              (UINT64)i, gVmxContext[i].ApicId));
      Failed++;
    }
  }

  if (Ctx->S3NumCpus > 1) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3 entry: %lu/%lu AP(s) parked (%lu configuration "
            "or IPI failure(s))\n",
            (UINT64)Parked, (UINT64)(Ctx->S3NumCpus - 1), (UINT64)Failed));
  }

  //
  // v48 (audit M-02): fail closed if ANY expected AP did not park.  The old
  // code logged and continued to VMXOFF + the real SLP_EN write, leaving an
  // AP in VMX non-root while the platform powered down.  There is no safe way
  // to resume the guest either (some APs may already be in the park stub, and
  // their OS trampoline vector is not known for firmware-started APs), so the
  // only honest outcome is to stop with a POST code: do not sleep, do not
  // continue on a half-parked machine.
  //
  if ((Failed != 0) || (Parked != Expected)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 entry: REFUSING to sleep - %lu expected AP(s), %lu "
            "parked, %lu failure(s).  A running/virtualized AP must never race "
            "the platform power-down; halting (POST 0xE4) instead.\n",
            (UINT64)Expected, (UINT64)Parked, (UINT64)Failed));
    Sse42HvPanicFatalBoot (Sse42HvPanicPathS3ParkRefusal, 0xE4, (UINT32)Failed);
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
  // ACPI requires the platform to flush caches before SLP_EN is set: the
  // platform may drop cache contents across S3 and retain only DRAM, so
  // anything dirty that the wake path depends on (the wake block/stub the
  // reset vector will read, the park flags the APs just published) has to be
  // in memory first.  The wake-chain path already does this in
  // S3WakeChainPublish; this PI path did not, which lost the flush on
  // production firmware even though the emulator keeps memory across a reset.
  //
  AsmWbinvd ();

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
  Sse42HvPanicFatalBoot (Sse42HvPanicPathS3SleepFailure, 0xE9, 0);
  return FALSE;                     // unreachable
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
//
// v42 (audit H): S3FindFadt walks firmware-supplied RSDT/XSDT entries and
// previously dereferenced each entry's signature before any bound was known and
// never validated a checksum.  A stale slot could point at a short object and
// the 4-byte signature read then consumed whatever followed it; a corrupted
// FADT was accepted as the wake-chain root.  Length first, then checksum, then
// signature - the same order MadtX2Apic.c now uses.
//
STATIC
BOOLEAN
S3TableChecksumOk (
  IN CONST UINT8  *Table,
  IN UINTN         Len
  )
{
  UINT8  Sum = 0;
  UINTN  i;

  for (i = 0; i < Len; i++) {
    Sum = (UINT8)(Sum + Table[i]);
  }
  return (BOOLEAN)(Sum == 0);
}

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
  UINT32 SdtLength;

  if (gST == NULL || gST->ConfigurationTable == NULL) {
    return NULL;
  }
  //
  // V29: validate the RSDP signature instead of trusting the GUID alone, and
  // prefer the ACPI 1.0 entry - the same rule MadtFindRsdp and AcpiSleep's
  // FindRsdp use.  OVMF publishes the ACPI 2.0 entry with its VendorTable
  // pointing at RSDP+0x14 (the length field), not at the RSDP base (measured;
  // see the comment in MadtFindRsdp), so reading offset 15/24 from that
  // pointer walks into the middle of the RSDP.  The signature check rejects it
  // and the ACPI 1.0 entry (the real RSDP base) is used instead.
  //
  for (i = 0; i < gST->NumberOfTableEntries; i++) {
    if (CompareGuid (&gST->ConfigurationTable[i].VendorGuid, &gEfiAcpi10TableGuid) &&
        RsdpSignatureOk ((UINT8 *)gST->ConfigurationTable[i].VendorTable)) {
      Rsdp = (UINT8 *)gST->ConfigurationTable[i].VendorTable;
      break;
    }
  }
  if (Rsdp == NULL) {
    for (i = 0; i < gST->NumberOfTableEntries; i++) {
      if (CompareGuid (&gST->ConfigurationTable[i].VendorGuid, &gEfiAcpi20TableGuid) &&
          RsdpSignatureOk ((UINT8 *)gST->ConfigurationTable[i].VendorTable)) {
        Rsdp = (UINT8 *)gST->ConfigurationTable[i].VendorTable;
        break;
      }
    }
  }
  if (Rsdp == NULL) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] S3: no valid RSDP in the config table\n"));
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
  //
  // A table shorter than its own header (or absurdly long) cannot be walked;
  // the subtraction below would underflow into a huge Count.  The walker must
  // be the RSDT/XSDT this RSDP selected, and its checksum must cover the length
  // we are about to trust.
  //
  SdtLength = *(UINT32 *)(Sdt + 4);
  if ((SdtLength < 36) || (SdtLength > 0x00100000)) {
    return NULL;
  }
  if (!(((*(UINT32 *)Sdt == 0x54445352u) && (Size == 4)) ||   /* RSDT */
        ((*(UINT32 *)Sdt == 0x54445358u) && (Size == 8))) ||  /* XSDT */
      !S3TableChecksumOk (Sdt, SdtLength)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3: SDT at %p is not a checksum-valid RSDT/XSDT\n", Sdt));
    return NULL;
  }
  Count = (SdtLength - 36) / Size;
  if (Count > 128) {
    Count = 128;
  }
  for (i = 0; i < Count; i++) {
    UINT8   *T = (Size == 8)
                   ? (UINT8 *)(UINTN)*(UINT64 *)(Sdt + 36 + i * 8)
                   : (UINT8 *)(UINTN)*(UINT32 *)(Sdt + 36 + i * 4);
    UINT32   Len;

    if (T == NULL) {
      continue;
    }
    Len = *(UINT32 *)(T + 4);
    if ((Len < 36) || (Len > 0x00100000)) {
      continue;
    }
    if (!S3TableChecksumOk (T, Len)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3: table at %p has a bad checksum - skipped\n", T));
      continue;
    }
    if (*(UINT32 *)T == 0x50434146) {   /* "FACP" */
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

  //
  // Same length gate as S3WakeChainPrepare: a pre-2.0 FADT has no
  // X_FIRMWARE_CTRL field, and reading offset 0x84 from it would fabricate a
  // waking vector out of the following table.
  //
  if (*(UINT32 *)(UINTN)(Fadt + 4) >= 0x88) {
    Facs = *(UINT64 *)(UINTN)(Fadt + 0x84);          // X_FIRMWARE_CTRL
  }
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
