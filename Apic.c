/** @file
  x2APIC virtualization for first-generation VT-x (Penryn/Wolfdale).

  The hardware has no x2APIC and no APIC-access virtualization, so the MSR
  range 0x800-0x8FF cannot be executed natively.  The MSR bitmap already traps
  every MSR by default, so each access arrives at HandleMsrRead/HandleMsrWrite;
  this module gives those accesses x2APIC semantics by forwarding them to the
  *real* local APIC, which the platform keeps in xAPIC mode at 0xFEE00000.

  Forwarding (not a software LAPIC) keeps every hardware behaviour that matters
  - interrupt delivery, ISR/IRR/TMR state, EOI ordering, IPI delivery including
  shorthand forms, LVT entries and the LAPIC timer - while presenting the
  register interface Windows expects from an x2APIC.

  IA32_APIC_BASE (0x1B) bit 10 (x2APIC enable) is *shadowed*: the host APIC is
  never switched to x2APIC mode (Penryn would #GP), so the bit exists only as
  software state that gates this forwarding path.
**/

#include "Apic.h"
#include "Internal.h"

#include <Library/BaseLib.h>
#include <Library/IoLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>

#define APIC_MMIO_BASE_DEFAULT   0xFEE00000u

//
// IA32_APIC_BASE software bits (SDM Vol. 3A 10.4.4).
//
#define APIC_BASE_BSP              0x0000000000000100ULL
#define APIC_BASE_X2APIC_ENABLE    0x0000000000000400ULL
#define APIC_BASE_GLOBAL_ENABLE    0x0000000000000800ULL

//
// xAPIC register offsets (Intel SDM Vol 3A, 10.4.1) used for forwarding.
//
#define XAPIC_TPR      0x080
#define XAPIC_PPR      0x0A0
#define XAPIC_EOI      0x0B0
#define XAPIC_LDR      0x0D0
#define XAPIC_SVR      0x0F0
#define XAPIC_ISR      0x100
#define XAPIC_TMR      0x180
#define XAPIC_IRR      0x200
#define XAPIC_ESR      0x280
#define XAPIC_LVT_CMCI 0x2F0
#define XAPIC_ICR_LOW  0x300
#define XAPIC_ICR_HIGH 0x310
#define XAPIC_LVT_TIMER 0x320
#define XAPIC_LVT_THERMAL 0x330
#define XAPIC_LVT_PERFMON 0x340
#define XAPIC_LVT_LINT0 0x350
#define XAPIC_LVT_LINT1 0x360
#define XAPIC_LVT_ERROR 0x370
#define XAPIC_TIMER_INIT 0x380
#define XAPIC_TIMER_CUR  0x390
#define XAPIC_TIMER_DIV  0x3E0

//
// ICR low bits.
//
#define XAPIC_ICR_SELF_SHORTHAND  0x00040000u   // delivery shorthand: self
#define XAPIC_ICR_ALLBUTSELF      0x000C0000u   // shorthand: all excluding self

//
// ICR low bits used to send an INIT.  Bit 12 is the read-only delivery-status
// bit; the low half must not be written while it reads 1 (the write is lost).
// Delivery mode 5 (INIT) is bits 10:8, level assert is bit 14, edge is bit 15.
//
#define XAPIC_ICR_DELIVERY_BUSY   BIT12
#define XAPIC_ICR_INIT_ASSERT     0x00004500u
#define XAPIC_ICR_SIPI_ASSERT     0x00004600u

STATIC BOOLEAN  mX2ApicMode[SSE42HV_MAX_VCPU];   // per CPU: each APIC has its own mode

//
// Software shadow of IA32_APIC_BASE.  Defaults to enabled (bit 11) on the BSP
// (bit 8) at 0xFEE00000.  The host MSR is NEVER written with the guest's value:
// bit 10 (x2APIC enable) does not exist on Penryn and would #GP, and the base
// address must stay where the firmware mapped the real APIC.
//
// Per-CPU shadow of IA32_APIC_BASE.
//
// This used to be one hardcoded value, 0xFEE00800, which has bit 11 (global
// enable) set but bit 8 (BSP) CLEAR - and it was returned for every CPU.  Any
// guest that asks "is this processor the bootstrap processor?" by testing bit 8
// therefore decides that *no* CPU is the BSP.  OVMF's own firmware code does
// exactly that, and the symptom is an endless RDMSR 0x1B loop inside firmware
// services (measured: 469 reads in the last 5000 trace lines, every one
// returning 0xFEE00800).
//
// The real MSR has the right answer per CPU - bit 8 is set only on the BSP - so
// seed each shadow from the live value and keep it per CPU.
//
STATIC UINT64   mApicBaseMsr[SSE42HV_MAX_VCPU];
STATIC BOOLEAN  mApicBaseValid[SSE42HV_MAX_VCPU];

//
// Platform x2APIC lock.  Set at the OS handoff (ReadyToBoot, and again at
// ExitBootServices for firmware that dispatch it).  While set, every CPU's
// IA32_APIC_BASE reports x2APIC enabled, and writes that would clear the
// x2APIC or APIC-enable bits are ignored - the same contract Intel's
// ARCH_CAP_XAPIC_DISABLE / IA32_XAPIC_DISABLE_STATUS "legacy xAPIC disabled"
// mode provides on hardware whose firmware left x2APIC enabled and locked.
//
// Why this exists: Linux's check_x2apic() takes the BIOS-enabled path when
// IA32_APIC_BASE[10] already reads 1 at boot.  That path needs no hypervisor
// hook and no interrupt remapping - it is the one honest way to get a guest
// onto the x2APIC MSR interface without claiming a paravirtual interface
// this driver does not implement.  The later enable_IR_x2apic() ->
// try_to_enable_x2apic() runs x2apic_disable(), which gives up with
// "Cannot disable locked x2apic" only when x2apic_hw_locked() is true; the
// ARCH_CAPABILITIES MSR (see Msr.c/Cpuid.c) reports exactly that state.
//
STATIC BOOLEAN  mX2ApicPlatformLocked = FALSE;

//
// The firmware (firmware MP services, OVMF, Clover) runs with the real
// APIC_BASE - xAPIC - exactly as before.  Only the OS handoff opts into the
// x2APIC-only virtual platform.
//
VOID
ApicLockX2ApicPlatform (
  VOID
  )
{
  UINTN  Cpu;

  if (mX2ApicPlatformLocked) {
    return;
  }
  mX2ApicPlatformLocked = TRUE;
  for (Cpu = 0; Cpu < SSE42HV_MAX_VCPU; Cpu++) {
    if (mApicBaseValid[Cpu]) {
      //
      // Only a CPU whose APIC is globally enabled can be in x2APIC mode.
      // (Every guest CPU here is: APIC_BASE[11] is set by firmware/INIT.)
      //
      if ((mApicBaseMsr[Cpu] & APIC_BASE_GLOBAL_ENABLE) != 0) {
        mApicBaseMsr[Cpu] |= APIC_BASE_X2APIC_ENABLE;
      }
    }
    mX2ApicMode[Cpu] = TRUE;
  }
  MemoryFence ();
  //
  // The VM-exit path runs from the relocated image copy, whose .data is a
  // snapshot taken at VmxHostPrepare().  This lock is taken later (OS
  // handoff), so the relocated copy must be told explicitly - otherwise the
  // guest's RDMSR/WRMSR emulation would still see x2APIC off.
  //
  VmxHostSyncScalar (&mX2ApicPlatformLocked, sizeof (mX2ApicPlatformLocked));
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] x2APIC platform locked for the OS: APIC_BASE[10]=1, "
          "ARCH_CAP_XAPIC_DISABLE reported (our own vendor, no KVM interface)\n"));
}

BOOLEAN
ApicX2ApicPlatformLocked (
  VOID
  )
{
  return mX2ApicPlatformLocked;
}

STATIC
UINTN
ApicCurrentCpu (
  VOID
  )
{
  UINTN  Cpu = VmxGetCurrentCpuIndex ();
  return (Cpu < SSE42HV_MAX_VCPU) ? Cpu : 0;
}

UINT64
ApicGetBaseMsr (
  VOID
  )
{
  UINTN  Cpu = ApicCurrentCpu ();

  if (!mApicBaseValid[Cpu]) {
    //
    // Seed from the live MSR: it carries the correct BSP flag for this CPU and
    // the real base the firmware chose.  Mask to base + the three software bits
    // (BSP 8, x2APIC 10, global enable 11).
    //
    mApicBaseMsr[Cpu] = AsmReadMsr64 (0x1B) & 0x00000000FFFFF900ULL;
    mApicBaseValid[Cpu] = TRUE;
  }
  if (mX2ApicPlatformLocked) {
    //
    // OS handoff: the virtual platform is x2APIC-only, exactly as the
    // ARCH_CAPABILITIES MSR tells the OS.  Enabling is only meaningful when
    // the APIC itself is globally enabled (bit 11).
    //
    if ((mApicBaseMsr[Cpu] & APIC_BASE_GLOBAL_ENABLE) != 0) {
      mApicBaseMsr[Cpu] |= APIC_BASE_X2APIC_ENABLE;
    }
    mX2ApicMode[Cpu] = TRUE;
  }
  //
  // v13: report the real APIC_BASE (no forced x2APIC) until the OS handoff
  // above.  Forcing it during the firmware run made EDK2's GetApicMode()
  // believe x2APIC was active while the guest was still in xAPIC, and the
  // MP-service AP wakeup loop then never finished its APIC-ID/mode handshake,
  // so StartupAllAPs blocked and the BSP never launched.
  //
  return mApicBaseMsr[Cpu];
}

VOID
ApicSetBaseMsr (
  IN UINT64  Value
  )
{
  UINT64  Merged;
  UINTN   Cpu = ApicCurrentCpu ();

  //
  // Pin the base address (bits 35:12) and the BSP flag (bit 8) from the seeded
  // host value.  The guest may only toggle the software bits: x2APIC enable
  // (10) and global enable (11).  Accepting guest base bits would let the guest
  // redirect ApicMmioBase() - the physical pointer every x2APIC MSR emulation
  // (EOI, ICR/IPI, timer, LVT) writes through - at arbitrary device memory.
  //
  Merged =
    (Value & (APIC_BASE_X2APIC_ENABLE | APIC_BASE_GLOBAL_ENABLE)) |
    (ApicGetBaseMsr () & 0x00000000FFFFF000ULL) |
    (ApicGetBaseMsr () & APIC_BASE_BSP);
  if (mX2ApicPlatformLocked) {
    //
    // The lock is real, not just a CPUID claim: once the OS handoff has
    // declared the platform x2APIC-only, a write that tries to clear the
    // x2APIC-enable or APIC-enable bit is ignored, exactly like hardware
    // whose IA32_XAPIC_DISABLE_STATUS[LEGACY_XAPIC_DISABLED] is set.
    //
    UINT64  Old = ApicGetBaseMsr ();

    if (((Value & APIC_BASE_X2APIC_ENABLE) == 0) &&
        ((Old & APIC_BASE_X2APIC_ENABLE) != 0)) {
      STATIC UINTN  LockedLogs = 0;
      if (LockedLogs++ < 4) {
        DEBUG ((DEBUG_WARN,
                "[Sse42Hv] APIC_BASE write 0x%lx ignored: x2APIC is locked "
                "for this platform\n", Value));
      }
      Merged |= APIC_BASE_X2APIC_ENABLE;
    }
    if ((Merged & APIC_BASE_X2APIC_ENABLE) != 0) {
      Merged |= APIC_BASE_GLOBAL_ENABLE;
    }
  }
  mApicBaseMsr[Cpu] = Merged;
  mApicBaseValid[Cpu] = TRUE;
  mX2ApicMode[Cpu]  = ((Merged & APIC_BASE_X2APIC_ENABLE) != 0);
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] APIC_BASE <- 0x%lx (x2APIC %a)\n",
          Value, mX2ApicMode[Cpu] ? "enabled" : "disabled"));
}

UINTN
ApicMmioBase (
  VOID
  )
{
  UINT64  Base = ApicGetBaseMsr () & ~((UINT64)0xFFF);
  if (Base == 0) {
    return (UINTN)APIC_MMIO_BASE_DEFAULT;
  }
  // Reject a nonsensical base (the guest may have written garbage).
  if ((Base < 0xF0000000ULL) || (Base > 0xFFFFFFFFULL)) {
    return (UINTN)APIC_MMIO_BASE_DEFAULT;
  }
  return (UINTN)Base;
}

BOOLEAN
ApicX2ApicMode (
  VOID
  )
{
  return mX2ApicMode[ApicCurrentCpu () % SSE42HV_MAX_VCPU];
}

VOID
ApicSetX2ApicMode (
  IN BOOLEAN  On
  )
{
  mX2ApicMode[ApicCurrentCpu () % SSE42HV_MAX_VCPU] = On;
}

/**
  Map an x2APIC MSR to the xAPIC MMIO offset of the same register.
  Returns TRUE and the offset when the MSR is one of the forwarded registers.
**/
STATIC
BOOLEAN
ApicMsrToOffset (
  IN  UINT32  Msr,
  OUT UINT32  *Offset
  )
{
  switch (Msr) {
    // 0x800/0x801 are reserved in the x2APIC map; the ID and version live at
    // 0x802/0x803 (MSR = 0x800 + (xAPIC offset >> 4): 0x20 -> 0x802,
    // 0x30 -> 0x803) and are synthesised in ApicMsrRead below.
    case 0x808: *Offset = XAPIC_TPR;         return TRUE;
    case 0x80A: *Offset = XAPIC_PPR;         return TRUE;   // processor priority
    case 0x80B: *Offset = XAPIC_EOI;         return TRUE;
    case 0x80D: *Offset = XAPIC_LDR;         return TRUE;
    case 0x80F: *Offset = XAPIC_SVR;         return TRUE;
    case 0x828: *Offset = XAPIC_ESR;         return TRUE;
    case 0x82F: *Offset = XAPIC_LVT_CMCI;    return TRUE;
    case 0x832: *Offset = XAPIC_LVT_TIMER;   return TRUE;
    case 0x833: *Offset = XAPIC_LVT_THERMAL; return TRUE;
    case 0x834: *Offset = XAPIC_LVT_PERFMON; return TRUE;
    case 0x835: *Offset = XAPIC_LVT_LINT0;   return TRUE;
    case 0x836: *Offset = XAPIC_LVT_LINT1;   return TRUE;
    case 0x837: *Offset = XAPIC_LVT_ERROR;   return TRUE;
    case 0x838: *Offset = XAPIC_TIMER_INIT;  return TRUE;
    case 0x839: *Offset = XAPIC_TIMER_CUR;   return TRUE;
    case 0x83E: *Offset = XAPIC_TIMER_DIV;   return TRUE;
    default:
      break;
  }
  // ISR / TMR / IRR: eight 32-bit registers each.
  if (Msr >= 0x810 && Msr <= 0x817) {
    *Offset = XAPIC_ISR + (Msr - 0x810) * 0x10;
    return TRUE;
  }
  if (Msr >= 0x818 && Msr <= 0x81F) {
    *Offset = XAPIC_TMR + (Msr - 0x818) * 0x10;
    return TRUE;
  }
  if (Msr >= 0x820 && Msr <= 0x827) {
    *Offset = XAPIC_IRR + (Msr - 0x820) * 0x10;
    return TRUE;
  }
  return FALSE;
}

BOOLEAN
ApicIsX2ApicMsr (
  IN UINT32  Msr
  )
{
  UINT32  Offset;

  //
  // 0x802 (ID) and 0x803 (version) have no MMIO twin - ApicMsrRead
  // synthesises them - so they are not in ApicMsrToOffset.  They must still
  // be recognised here or they fall through to the generic MSR path and read
  // as 0.  Measured: the Linux AP's secondary_startup_64 looks its CPU number
  // up with RDMSR 0x802, so a 0 answer makes CPU1 take the "APIC ID not found"
  // bail-out (or, worse, adopt CPU0's per-CPU data and stack) instead of
  // becoming CPU1.
  //
  if (Msr == 0x802 || Msr == 0x803) {
    return TRUE;
  }
  if (Msr == 0x830 || Msr == 0x83F) {       // ICR (64-bit) and Self IPI
    return TRUE;
  }
  return ApicMsrToOffset (Msr, &Offset);
}

/**
  Read one x2APIC MSR.  Returns EFI_UNSUPPORTED for MSRs this module does not
  model, so the caller can fall back to its generic behaviour.
**/
EFI_STATUS
ApicMsrRead (
  IN  UINT32  Msr,
  OUT UINT64  *Value
  )
{
  UINTN   Base;
  UINT32  Offset;

  if (Value == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  Base = ApicMmioBase ();

  //
  // Registers that have no MMIO twin are synthesised from the real APIC.
  //
  if (Msr == 0x802) {                          // x2APIC ID
    UINT32  ApicId;
    AsmCpuid (1, NULL, &ApicId, NULL, NULL);
    *Value = (UINT64)((ApicId >> 24) & 0xFF);
    return EFI_SUCCESS;
  }
  if (Msr == 0x803) {                          // x2APIC version
    *Value = 0x00050014ULL;                    // version 5, max LVT 6
    return EFI_SUCCESS;
  }
  //
  // x2APIC LDR (0x80D) must be synthesised from this CPU's APIC ID: the
  // hardware register holds a logical-destination bitmap, not a copy of any
  // guest-written value.  Flat logical mode: one bit per logical ID, in the
  // xAPIC position (bits 31:24) so both views agree.
  //
  if (Msr == 0x80D) {
    UINT32  LdrApicId;
    AsmCpuid (1, NULL, &LdrApicId, NULL, NULL);
    *Value = (UINT64)((((LdrApicId >> 24) >> 4) << 16) | (UINT32)(1u << ((LdrApicId >> 24) & 0xF)));
    return EFI_SUCCESS;
  }
  if (Msr == 0x830) {                          // ICR is 64-bit
    UINT64  Lo = MmioRead32 (Base + XAPIC_ICR_LOW);
    UINT64  Hi = MmioRead32 (Base + XAPIC_ICR_HIGH);
    *Value = ((UINT64)((Hi >> 24) & 0xFF) << 32) | Lo;
    return EFI_SUCCESS;
  }
  if (Msr == 0x83F) {                          // Self IPI is write-only
    *Value = 0;
    return EFI_SUCCESS;
  }
  if (!ApicMsrToOffset (Msr, &Offset)) {
    return EFI_UNSUPPORTED;
  }
  *Value = MmioRead32 (Base + Offset);
  return EFI_SUCCESS;
}

/**
  Write one x2APIC MSR, forwarding it to the real local APIC.
**/
EFI_STATUS
ApicMsrWrite (
  IN UINT32  Msr,
  IN UINT64  Value
  )
{
  UINTN   Base;
  UINT32  Offset;

  Base = ApicMmioBase ();

  if (Msr == 0x830) {                          // ICR: destination then command
      //
      // x2APIC puts the destination APIC ID in ICR bits 63:32; the xAPIC
      // ICR_HIGH register wants it in bits 31:24.  Writing it unshifted
      // sends every IPI to APIC ID 0 - i.e. back to the sender.
      //
      MmioWrite32 (Base + XAPIC_ICR_HIGH,
                  ((UINT32)((Value >> 32) & 0xFF)) << 24);
    MmioWrite32 (Base + XAPIC_ICR_LOW,  (UINT32)(Value & 0xFFFFFFFFu));
    return EFI_SUCCESS;
  }
  if (Msr == 0x83F) {                          // Self IPI
    UINT32  IcrLow = (UINT32)(Value & 0xFF) | XAPIC_ICR_SELF_SHORTHAND;
    MmioWrite32 (Base + XAPIC_ICR_LOW, IcrLow);
    return EFI_SUCCESS;
  }
  if (Msr == 0x802 || Msr == 0x803 || Msr == 0x800 || Msr == 0x801) {
    return EFI_SUCCESS;
  }
  if (!ApicMsrToOffset (Msr, &Offset)) {
    return EFI_UNSUPPORTED;
  }
  if (Msr == 0x80B) {                          // EOI
    MmioWrite32 (Base + XAPIC_EOI, 0);
    return EFI_SUCCESS;
  }
  if (Msr == 0x839) {                          // timer current count is RO
    return EFI_SUCCESS;
  }
  MmioWrite32 (Base + Offset, (UINT32)(Value & 0xFFFFFFFFu));
  return EFI_SUCCESS;
}

/**
  Send an INIT IPI to one APIC ID through the real local APIC.

  This is the hypervisor's own wake-up (not a forwarding of a guest IPI): on
  this CPU class the INIT signal is the only inter-processor event that reliably
  produces a VM exit in a guest that is halted in VMX non-root.  The sender-side
  SIPI launch in Msr.c uses it to make the target AP take an exit and run
  SipiEmulateAndLaunch, because a SIPI delivered to a non-root guest does not
  exit on this model.

  The physical local APIC is kept in xAPIC mode (see the file header), so the
  ICR is written through the MMIO window the platform mapped.  The guest's ICR
  write that triggered this call may still be in flight, so wait for the
  delivery-status bit to clear before writing, and again after.

  @param  DestApicId  Destination initial APIC ID (ICR high byte).
  @retval EFI_SUCCESS The INIT was accepted by the local APIC.
  @retval EFI_TIMEOUT The ICR stayed busy for a bounded number of polls.
**/
EFI_STATUS
ApicSendInitIpi (
  IN UINT32  DestApicId
  )
{
  UINTN             Base;
  volatile UINT32  *IcrLowReg;
  volatile UINT32  *IcrHighReg;
  UINTN             Spin;

  Base       = ApicMmioBase ();
  IcrLowReg  = (volatile UINT32 *)(Base + XAPIC_ICR_LOW);
  IcrHighReg = (volatile UINT32 *)(Base + XAPIC_ICR_HIGH);

  //
  // Bounded, but generous: the ICR clears as soon as the IPI is accepted, which
  // is microseconds in this emulator.
  //
  for (Spin = 0; Spin < 1000000; Spin++) {
    if ((*IcrLowReg & XAPIC_ICR_DELIVERY_BUSY) == 0) {
      break;
    }
  }
  if (Spin >= 1000000) {
    return EFI_TIMEOUT;
  }

  *IcrHighReg = ((DestApicId & 0xFF) << 24);
  *IcrLowReg  = XAPIC_ICR_INIT_ASSERT;

  for (Spin = 0; Spin < 1000000; Spin++) {
    if ((*IcrLowReg & XAPIC_ICR_DELIVERY_BUSY) == 0) {
      return EFI_SUCCESS;
    }
  }
  return EFI_TIMEOUT;
}

/**
  Send a SIPI (Startup IPI) to one APIC ID through the real local APIC.

  This is the launch signal for a CPU this driver parks in the WAIT_FOR_SIPI
  guest activity state: the SIPI is not "forwarded" to the guest, it makes the
  target take the architectural reason-4 VM exit, and HandleSipi then runs the
  OS trampoline through Sipi.c.  The vector is the OS's trampoline vector
  (vector << 12 is the real-mode start address), NOT the driver's stub page.

  The physical local APIC is kept in xAPIC mode (see the file header), so the
  ICR is written through the MMIO window.  Wait for the delivery-status bit to
  clear before writing (the guest's own ICR write may still be in flight) and
  again after.

  @param  DestApicId  Destination initial APIC ID (ICR high byte).
  @param  Vector      SIPI vector (bits 7:0, i.e. start address >> 12).
  @retval EFI_SUCCESS The SIPI was accepted by the local APIC.
  @retval EFI_TIMEOUT The ICR stayed busy for a bounded number of polls.
**/
EFI_STATUS
ApicSendSipi (
  IN UINT32  DestApicId,
  IN UINT8   Vector
  )
{
  UINTN             Base;
  volatile UINT32  *IcrLowReg;
  volatile UINT32  *IcrHighReg;
  UINTN             Spin;

  Base       = ApicMmioBase ();
  IcrLowReg  = (volatile UINT32 *)(Base + XAPIC_ICR_LOW);
  IcrHighReg = (volatile UINT32 *)(Base + XAPIC_ICR_HIGH);

  for (Spin = 0; Spin < 1000000; Spin++) {
    if ((*IcrLowReg & XAPIC_ICR_DELIVERY_BUSY) == 0) {
      break;
    }
  }
  if (Spin >= 1000000) {
    return EFI_TIMEOUT;
  }

  *IcrHighReg = ((DestApicId & 0xFF) << 24);
  *IcrLowReg  = XAPIC_ICR_SIPI_ASSERT | ((UINT32)Vector & 0xFF);

  for (Spin = 0; Spin < 1000000; Spin++) {
    if ((*IcrLowReg & XAPIC_ICR_DELIVERY_BUSY) == 0) {
      return EFI_SUCCESS;
    }
  }
  return EFI_TIMEOUT;
}

/**
  Self-test: exercises the forwarding path without generating interrupts.
  Writes TPR and reads it back, reads LDR / SVR / ISR, and checks the x2APIC ID
  against CPUID.
**/
EFI_STATUS
ApicSelfTest (
  OUT UINT32  *Failures
  )
{
  UINT64   Tpr = 0, TprBack = 0, Ldr = 0, Svr = 0, Isr = 0, Id = 0;
  UINT64   SavedTpr = 0;
  UINT32   Fails = 0;
  UINT32   ApicId;

  if (Failures == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (EFI_ERROR (ApicMsrRead (0x808, &SavedTpr))) {
    *Failures = 1;
    return EFI_DEVICE_ERROR;
  }

  // TPR write/read-back (value 0x20 is a legal priority level).
  if (EFI_ERROR (ApicMsrWrite (0x808, 0x20)) ||
      EFI_ERROR (ApicMsrRead (0x808, &TprBack)) ||
      ((TprBack & 0xFF) != 0x20)) {
    Fails++;
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] x2APIC: TPR read-back failed (got 0x%lx)\n", TprBack));
  }
  Tpr = TprBack;

  // Restore the TPR we found.
  ApicMsrWrite (0x808, SavedTpr);

  EFI_STATUS  St;
  St = ApicMsrRead (0x80D, &Ldr);
  if (EFI_ERROR (St)) {
    Fails++;
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] x2APIC: LDR read failed\n"));
  }
  St = ApicMsrRead (0x80F, &Svr);
  if (EFI_ERROR (St)) {
    Fails++;
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] x2APIC: SVR read failed\n"));
  }
  St = ApicMsrRead (0x810, &Isr);
  if (EFI_ERROR (St)) {
    Fails++;
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] x2APIC: ISR read failed\n"));
  }
  St = ApicMsrRead (0x802, &Id);
  if (EFI_ERROR (St)) {
    Fails++;
  } else {
    AsmCpuid (1, NULL, &ApicId, NULL, NULL);
    if (Id != (UINT64)((ApicId >> 24) & 0xFF)) {
      Fails++;
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] x2APIC: ID mismatch MSR=0x%lx CPUID=0x%x\n",
              Id, (ApicId >> 24) & 0xFF));
    }
  }

  if (Fails == 0) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] x2APIC self-test OK: tpr=0x%lx ldr=0x%lx svr=0x%lx isr=0x%lx id=%lu\n",
            Tpr, Ldr, Svr, Isr, Id));
  } else {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] x2APIC self-test FAIL: %u check(s)\n", Fails));
  }
  *Failures = Fails;
  return (Fails == 0) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}