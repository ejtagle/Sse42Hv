/** @file
  AMD-V (SVM) S3: the entry trap, the post-reset resume, and the re-park.

  See hw/svm/SvmS3.h for the contract and docs/S3_SVM_AP_RESUME.md for the
  measured evidence.  The short version: S3 is a package reset, so the S3
  #VMEXIT is never resumed; the platform restarts at our stub, the stub
  rebuilds SVM from the reset state, re-parks every AP and VMRUNs the guest at
  the vector the guest itself published.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/SerialPortLib.h>
#include <Library/CpuLib.h>

#include "Svm.h"
#include "SvmS3.h"
#include "S3Wake.h"
#include "Apic.h"
#include "Emulator.h"
#include "Sse42HvBackend.h"

#if SSE42HV_SVM_LAUNCH

//
// Not in Svm.h because only the self-test guests used it until now.
//
extern VOID
SvmFillRealModeSegment (
  IN OUT SVM_SEGMENT  *Segment,
  IN     UINT16        Selector,
  IN     UINT16        Attrib
  );

//
// AcpiSleep.c's API.  Declared here instead of including Internal.h: this
// translation unit must not pull the VMX type graph in, and these three
// prototypes are the whole dependency.
//
extern BOOLEAN
Sse42HvAcpiNormalizeSleepWrite (
  IN  UINT16  Port,
  IN  UINT8   Size,
  IN  UINT64  Value,
  IN  UINT16  Pm1a,
  IN  UINT16  Pm1b,
  OUT UINT16  *Value16
  );

extern UINT16
Sse42HvAcpiGetSleepPort (
  VOID
  );

extern UINT16
Sse42HvAcpiGetSleepPortB (
  VOID
  );

//
// AcpiSleep.c's scan (learns the PM1 ports and the \_S3/\_S5 SLP_TYP values)
// and S3Resume.c's FACS cache.  Declared here for the same reason as the three
// above: this unit must not pull Internal.h in.
//
extern VOID
Sse42HvAcpiScanAndPatch (
  VOID
  );

extern VOID
S3WakeChainPrepare (
  VOID
  );

//
// The CR0/CR4 the 16-bit stage loads on the AMD-V path.  Unlike VT-x there are
// no capability MSRs to consult: AMD64 mandates PG/PE/PAE and the 64-bit C
// stage needs OSFXSR/OSXMMEXCPT for its SSE spills.  CD/NW are the reset value
// of CR0 and are kept (the identity map is still used; caching policy is not
// what this stage is about), exactly like the VT-x block's CR0.
//
#define SVM_S3_WAKE_CR0  (BIT31 | BIT30 | BIT29 | BIT5 | BIT4 | BIT0)  // PG|CD|NW|NE|ET|PE
#define SVM_S3_WAKE_CR4  (BIT10 | BIT9 | BIT5)                        // OSXMMEXCPT|OSFXSR|PAE

//
// The arm state, in the RELOCATED COPY (which is where the SLP_EN trap and the
// wake entry run).  Published by S3SvmSyncArmState() from the original image.
//
STATIC S3_ARM_STATE  mS3State;
STATIC BOOLEAN       mS3StateValid;
STATIC BOOLEAN       mS3Done;          ///< SvmS3GuestFinalize ran (idempotent)

/**
  TRUE when the port is a PM1_CNT register this boot traps.

  Both the encoder and the I/O exit handler call this, so the bitmap and the
  handler cannot disagree about what a sleep register is.
**/
BOOLEAN
SvmS3IsSleepPort (
  IN UINT16  Port
  )
{
  UINT16  Pm1a = (UINT16)mS3State.Pm1aPort;
  UINT16  Pm1b = (UINT16)mS3State.Pm1bPort;

  if (Pm1a != 0) {
    if ((Port == Pm1a) || (Port == (UINT16)(Pm1a + 1))) {
      return TRUE;
    }
  }
  if (Pm1b != 0) {
    if ((Port == Pm1b) || (Port == (UINT16)(Pm1b + 1))) {
      return TRUE;
    }
  }
  return FALSE;
}

/**
  TRUE when the AMD-V deferred launch is armed and will own this boot.
**/
BOOLEAN
S3SvmLaunchArmed (
  VOID
  )
{
  return SvmDeferredLaunchArmed ();
}

/**
  TRUE when the AMD-V AP park was prepared for exactly this many CPUs.
**/
BOOLEAN
S3SvmParkReady (
  IN UINTN  NumCpus
  )
{
  return SvmApIsParkPrepared (NumCpus);
}

/**
  The AMD-V identity PML4 the wake stub switches to.
**/
UINT64
S3SvmIdentityPml4 (
  VOID
  )
{
  return SvmHostPml4Physical ();
}

/**
  Set one port's intercept bit in an IOPM page.
**/
STATIC
VOID
SvmS3IopmTrapPort (
  IN OUT UINT8   *Iopm,
  IN     UINT16   Port
  )
{
  Iopm[Port >> 3] |= (UINT8)(1u << (Port & 7u));
}

/**
  Publish the arm state into the relocated copy.

  ONE IMAGE, BOTH BACK-ENDS: the shared S3 wake-chain code calls this on every
  firmware, so the backend test is HERE.  On a VT-x boot there is no SVM
  relocated copy and nothing may be published into one: returning early keeps
  the AMD-V S3 state machine out of the Intel path entirely (it used to be
  "a no-op" only because the SVM code was compiled out of the shipped image).
**/
VOID
S3SvmSyncArmState (
  VOID
  )
{
  if (gSse42HvBackend != Sse42HvBackendSvm) {
    return;
  }

  S3GetArmState (&mS3State);
  mS3StateValid = TRUE;
  SvmHostSyncScalar (&mS3State, sizeof (mS3State));
  SvmHostSyncScalar (&mS3StateValid, sizeof (mS3StateValid));
}

/**
  Fail closed after the reset: mark the wake block, print the step and halt.

  There is no safe alternative.  Returning would run the OS's wake image on
  bare metal with the hypervisor's CPUID promises still in the guest's memory.
**/
STATIC
VOID
SvmS3Fail (
  IN UINTN   WakePage,
  IN UINT32  Step,
  IN UINT64  Detail
  )
{
  S3WakeBlockMarkFailure (WakePage, Step, Detail);
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] S3-SVM: FATAL step=%u detail=0x%lx - halting (fail closed: "
          "the OS must never run bare after an S3 resume)\n",
          Step, Detail));
  CpuDeadLoop ();
}

/**
  Build the BSP's wake VMCB: the guest's own waking vector, real mode, the same
  shape a real reset entry has (CS.selector = vector >> 4, CS.base = vector &
  0xFFFF0, IP = vector & 0xF, CR0 = ET only, EFER.SVME set because every VMCB
  guest needs it).  The selector is part of the state: the OS trampoline reads
  CS and derives DS from it before its LGDT.

  @param[in,out] Vcpu    The BSP.
  @param[in]     Vector  The guest's stashed FIRMWARE_WAKING_VECTOR.
**/
STATIC
VOID
SvmS3BuildWakeVmcb (
  IN OUT SVM_VCPU  *Vcpu,
  IN     UINT32     Vector
  )
{
  SVM_VMCB  *Vmcb;

  Vmcb = Vcpu->Vmcb;
  ZeroMem (Vmcb, SVM_VMCB_SIZE);

  //
  // The intercept set is the OS-facing launch's: I/O (the wake code's serial
  // and timer ports), MSR (the policy's rows), CPUID (the overlay), HLT (an
  // idle, resumed in place via HltResumable), SHUTDOWN, and #UD so the
  // emulator sees SSE4.2 on a K8.  No CR intercepts: the wake code installs its
  // own page tables and the CPU runs them natively, exactly like bare metal.
  //
  Vmcb->Control.Intercept           = SVM_INTERCEPT_HLT | SVM_INTERCEPT_SHUTDOWN |
                                      SVM_INTERCEPT_IO | SVM_INTERCEPT_MSR |
                                      SVM_INTERCEPT_CPUID;
  //
  // The APs were re-parked before this VMCB was built, and their VV cache was
  // invalidated with the sleep: a re-parked AP's next INIT must be able to ring
  // this CPU so the scan/capture resolution can run.  The gate was reinstalled
  // immediately before the re-park, so the decision below is the live one.
  //
  if (SvmApDoorbellArmAtLaunch ()) {
    Vmcb->Control.Intercept |= SVM_INTERCEPT_NMI;
  }
  Vmcb->Control.InterceptExceptions = BIT6;      // #UD -> the emulator
  Vmcb->Control.IopmBasePa          = Vcpu->Published.IopmPhysical;
  Vmcb->Control.MsrpmBasePa         = Vcpu->Published.MsrpmPhysical;
  Vmcb->Control.GuestAsid           = Vcpu->Published.CpuIndex + 1;
  Vmcb->Control.TlbControl          = 1;
  Vmcb->Control.IntCtl              = 0;         // V_TPR = 0, as at reset
  Vmcb->Control.ExitCode            = SVM_EXIT_INVALID;

  SvmFillRealModeSegment (&Vmcb->Save.Es, 0, 0x0092);
  SvmFillRealModeSegment (&Vmcb->Save.Ss, 0, 0x0092);
  SvmFillRealModeSegment (&Vmcb->Save.Ds, 0, 0x0092);
  SvmFillRealModeSegment (&Vmcb->Save.Fs, 0, 0x0092);
  SvmFillRealModeSegment (&Vmcb->Save.Gs, 0, 0x0092);
  SvmFillRealModeSegment (&Vmcb->Save.Cs, 0, 0x009A);
  //
  // The selector is the real-mode one, NOT zero: CS.base alone is not enough.
  // The guest trampoline at the waking vector derives DS from CS (the AP SIPI
  // path enters the same code with CS = VV << 8) and then runs `addr32 lgdt
  // [0xC]`, which resolves through DS.  A zero selector makes DS.base 0, so
  // that LGDT reads the zeroed IVT at 0x000C and leaves GDTR = 0/0; the
  // protected-mode far jump that follows then triple-faults.  Measured in the
  // flat WinPE AMD-V cell (wake guest entered at 0x100:0 with CS = 0: #VMEXIT
  // 0x7F at rip=0x675, GDTR 0x0/0x0).
  //
  Vmcb->Save.Cs.Selector = (UINT16)((Vector >> 4) & 0xFFFFULL);
  Vmcb->Save.Cs.Base     = (UINT64)Vector & 0xFFFF0ULL;

  //
  // Real-mode descriptor tables: the IVT at 0, limit 0xFFFF.  The wake code
  // installs its own GDT/IDT as it leaves real mode; until then a fault is a
  // real reset, exactly as on bare metal.
  //
  Vmcb->Save.Gdtr.Base = 0;
  Vmcb->Save.Gdtr.Limit = 0xFFFF;
  Vmcb->Save.Idtr.Base = 0;
  Vmcb->Save.Idtr.Limit = 0xFFFF;
  Vmcb->Save.Ldtr.Selector = 0;
  Vmcb->Save.Ldtr.Attrib = 0;
  Vmcb->Save.Ldtr.Limit = 0;
  Vmcb->Save.Ldtr.Base = 0;
  Vmcb->Save.Tr.Selector = 0;
  Vmcb->Save.Tr.Attrib = 0x008B;                 // busy 32-bit TSS
  Vmcb->Save.Tr.Limit = 0x0067;
  Vmcb->Save.Tr.Base = 0;
  Vmcb->Save.Cpl    = 0;
  Vmcb->Save.Cr0    = 0x00000010ULL;             // ET only: PE=0, PG=0
  Vmcb->Save.Cr3    = 0;
  Vmcb->Save.Cr4    = 0;
  Vmcb->Save.Efer   = SVM_EFER_SVME;
  Vmcb->Save.Rflags = 0x00000002ULL;             // IF=0, as at reset
  Vmcb->Save.Rip    = (UINT64)Vector & 0xFULL;
  Vmcb->Save.Rsp    = 0x00001000ULL;
  Vmcb->Save.Rax    = 0;
  Vmcb->Save.Dr6    = 0xFFFF0FF0ULL;
  Vmcb->Save.Dr7    = 0x00000400ULL;

  Vcpu->MsrInterceptsOn = TRUE;
  Vcpu->IoInterceptsOn  = TRUE;
  Vcpu->HltResumable    = TRUE;                  // an HLT is an idle, not a stop
}

/**
  The post-reset entry.  Called from S3WakeChainEntry() in long mode on the
  identity map, from the relocated copy.  Never returns on success; halts on
  every failure.
**/
BOOLEAN
S3SvmWakeEntry (
  IN UINTN  WakePage
  )
{
  UINT8            *P = (UINT8 *)WakePage;
  SVM_VCPU         *Vcpu = &gSvmVcpu[0];
  SVM_VMCB         *Vmcb;
  UINT32            Vector;
  UINT64            VmCr;
  UINT64            SavedEfer = 0;
  UINT64            HsavedPa;
  EFI_STATUS        Status;

  if (*(volatile UINT32 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_BACKEND) !=
      S3_WAKE_BACKEND_SVM) {
    return FALSE;
  }

  SerialPortInitialize ();

  Vector = *(volatile UINT32 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_OSVECTOR);
  DEBUG ((DEBUG_INFO,
          "\n[Sse42Hv] S3-SVM: post-reset entry - wake page 0x%lx, guest vector "
          "0x%x (stashed raw 0x%lx/0x%lx), %lu CPU(s), HSAVE=0x%lx VMCB=0x%lx\n",
          (UINT64)WakePage, Vector,
          *(volatile UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_OSVEC32_RAW),
          *(volatile UINT64 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_OSVEC64_RAW),
          (UINT64)*(volatile UINT32 *)(P + S3_WAKE_BLOCK_OFF + S3_WB_CPUCOUNT),
          Vcpu->Published.HsavedPhysical, Vcpu->Published.VmcbPhysical));
  if ((Vector == 0) || (Vector >= 0x100000)) {
    SvmS3Fail (WakePage, 9, Vector);
  }

  //
  // 1. VM_CR: the fail-closed gate BEFORE assuming EFER.SVME can be set.
  //
  // VM_CR.LOCK survives INIT and SKINIT (APM Vol. 2 section 15.21.8), but a
  // true power cycle is a separate question, and some firmware re-asserts a
  // BIOS SVM-disable policy during even the abbreviated resume POST.  A locked
  // SVMDIS therefore means "this machine will not let us rebuild the
  // hypervisor" - a refusal with a message, never a silent degrade.
  //
  VmCr = AsmReadMsr64 (SVM_MSR_VM_CR);
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3-SVM: VM_CR=0x%lx SVMDIS=%u LOCK=%u\n",
          VmCr, (UINT32)((VmCr & SVM_VM_CR_SVMDIS) != 0 ? 1 : 0),
          (UINT32)((VmCr & SVM_VM_CR_LOCK) != 0 ? 1 : 0)));
  if ((VmCr & SVM_VM_CR_SVMDIS) != 0) {
    if ((VmCr & SVM_VM_CR_LOCK) != 0) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3-SVM: REFUSED - SVM is locked off (VM_CR.LOCK=1, "
              "SVMDIS=1) after the resume POST.  The hypervisor cannot be "
              "rebuilt on this machine; halting rather than resuming bare\n"));
      SvmS3Fail (WakePage, 10, VmCr);
    }
    AsmWriteMsr64 (SVM_MSR_VM_CR, VmCr & ~(UINT64)SVM_VM_CR_SVMDIS);
    VmCr = AsmReadMsr64 (SVM_MSR_VM_CR);
    if ((VmCr & SVM_VM_CR_SVMDIS) != 0) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3-SVM: REFUSED - VM_CR.SVMDIS would not clear "
              "(write ignored, VM_CR=0x%lx) - halting\n", VmCr));
      SvmS3Fail (WakePage, 11, VmCr);
    }
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3-SVM: VM_CR.SVMDIS was re-asserted by the resume POST "
            "and has been cleared (VM_CR=0x%lx); LOCK is clear so this is the "
            "firmware's policy, not a hardware veto\n", VmCr));
  }

  //
  // 2. EFER.SVME + VM_HSAVE_PA, verified by read-back.  SvmEnable refuses a
  //    set SVMDIS itself, so reaching here means the write is legal.
  //
  HsavedPa = Vcpu->Published.HsavedPhysical;
  if ((HsavedPa == 0) || ((HsavedPa & 0xFFF) != 0)) {
    SvmS3Fail (WakePage, 12, HsavedPa);
  }
  Status = SvmEnable (HsavedPa, &SavedEfer);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3-SVM: SvmEnable(0x%lx) failed: %r (VM_CR=0x%lx "
            "EFER=0x%lx)\n", HsavedPa, Status,
            AsmReadMsr64 (SVM_MSR_VM_CR), AsmReadMsr64 (SVM_MSR_EFER)));
    SvmS3Fail (WakePage, 13, (UINT64)Status);
  }
  if ((AsmReadMsr64 (SVM_MSR_EFER) & SVM_EFER_SVME) == 0) {
    SvmS3Fail (WakePage, 14, AsmReadMsr64 (SVM_MSR_EFER));
  }
  if ((AsmReadMsr64 (SVM_MSR_VM_HSAVE_PA) & ~(UINT64)0xFFF) != HsavedPa) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3-SVM: VM_HSAVE_PA read back 0x%lx, expected 0x%lx - "
            "halting\n", AsmReadMsr64 (SVM_MSR_VM_HSAVE_PA), HsavedPa));
    SvmS3Fail (WakePage, 15, AsmReadMsr64 (SVM_MSR_VM_HSAVE_PA));
  }
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3-SVM: SVM re-enabled from the reset state - EFER=0x%lx "
          "(SVME=1), VM_HSAVE_PA=0x%lx, host identity CR3=0x%lx\n",
          AsmReadMsr64 (SVM_MSR_EFER), HsavedPa, S3SvmIdentityPml4 ()));

  //
  // 3. The VV capture cache and the parked mask were learned against the
  //    pre-sleep trampoline; the guest's resume code may rebuild or move it, so
  //    none of it is evidence about the resumed guest.  Invalidate BEFORE the
  //    park so the re-park starts from a clean state.
  //
  SvmApS3InvalidateCache ();
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3-SVM: VV capture cache invalidated (Vv/scan result "
          "cleared: the trampoline may have moved across the sleep)\n"));

  //
  // 4. Re-park every AP.  The ExitBootServices wrapper does not fire again, so
  //    this is the only point at which the APs can be brought back under SVM
  //    before OS code runs.  A failure is fail-closed inside SvmApS3Repark.
  //
  //    The NMI doorbell's host gate was reset with everything else, and the VV
  //    cache is gone, so a re-parked AP's later INIT needs the doorbell again to
  //    give this CPU the exit that runs the scan/ICR resolution.  Install the
  //    gate BEFORE the re-park so every status page it writes says whether the
  //    AP may ring.  Two facts make this rebuild mandatory rather than
  //    idempotent: this stage runs on the wake stub's IDTR (0/0xFFFF), and the
  //    cold-boot `ready` flag in preserved RAM may still read TRUE - the API
  //    checks the live IDTR, not just the flag, so the gate is installed over
  //    the stub's table.  Without it the AP's NMI doorbell faults with no host
  //    gate (host #GP at AsmSvmStgi -> reset) once the resumed OS starts an AP.
  //
  SvmHostInstallNmiGate ();
  if (!SvmApS3Repark ()) {
    SvmS3Fail (WakePage, 16, 0);
  }

  //
  // 5. Re-verify the launch invariant with the CPU set the guest was given.  A
  //    machine whose boot advertised two virtualized CPUs still has two after
  //    the resume (the same MADT survives in the reserved page), and both are
  //    re-parked, so the invariant must be asked about that set - not about the
  //    old BSP-only pin.  SvmHostGuestCpuCount() is 0 before the boot pin, and
  //    then one CPU is the only set that can be proven.
  //
  {
    UINT32  Visible;

    Visible = SvmHostGuestCpuCount ();
    if (Visible == 0) {
      Visible = 1;
    }
    Status = SvmApVerifyLaunchInvariant (Visible);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3-SVM: launch invariant FAILED after the resume (%r) - "
              "halting\n", Status));
      SvmS3Fail (WakePage, 17, (UINT64)Status);
    }
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3-SVM: invariant holds - guest_visible_cpus=%u (every "
            "one of them virtualized), every AP re-parked\n", Visible));
  }

  //
  // 6. Enter the guest at the STASHED vector.  Deliberately NOT a resume of the
  //    SLP_EN exit: that instruction is gone with the reset, and the guest
  //    expects to be entered at its waking vector.  The run loop is the same
  //    exit trampoline every launched guest uses, so the guest's #UD/MSR/IO
  //    exits keep flowing through SvmExitDispatch and the emulator.
  //
  Vmcb = Vcpu->Vmcb;
  SvmS3BuildWakeVmcb (Vcpu, Vector);
  ZeroMem (&gGuest[0], sizeof (gGuest[0]));
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3-SVM: VMRUN -> guest at CS:IP %04x:%04x (linear 0x%x), "
          "real mode, the guest's own stashed waking vector\n",
          (UINT32)((Vector >> 4) & 0xFFFF), (UINT32)(Vector & 0xF), Vector));

  //
  // The resumed OS installs its own page tables in this run: the emulator must
  // translate through the VMCB's CR3/CR4/EFER, exactly as it must for the
  // deferred launch (see SvmPagingStateProviderOn).
  //
  SvmPagingStateProviderOn (Vcpu);
  (VOID)AsmSvmRunLoop (Vcpu->Published.VmcbPhysical, Vmcb, &gGuest[0], 0);
  SvmPagingStateProviderOff ();

  //
  // The guest stopped or an exit could not be handled.  Either way the machine
  // is inside a half-resumed OS: halt rather than continue.
  //
  SvmS3Fail (WakePage, 18, 0);
  return TRUE;
}

/**
  One intercepted OUT to a PM1_CNT register, from the AMD-V I/O exit handler.
**/
EFI_STATUS
SvmS3HandleSleepWrite (
  IN OUT VOID    *VcpuVirtual,
  IN OUT VOID    *Guest,
  IN     UINT16   Port,
  IN     UINT32   Size,
  IN     UINT64   Value
  )
{
  SVM_VCPU  *Vcpu = (SVM_VCPU *)VcpuVirtual;
  UINT16     Pm1a = (UINT16)mS3State.Pm1aPort;
  UINT16     Pm1b = (UINT16)mS3State.Pm1bPort;
  UINT16     Value16;
  UINT32     SleepClass;
  S3_ARM_STATE  State;

  (VOID)Vcpu;
  (VOID)Guest;

  if (!Sse42HvAcpiNormalizeSleepWrite (Port, (UINT8)Size, Value, Pm1a, Pm1b,
                                       &Value16)) {
    return EFI_UNSUPPORTED;                 // not a PM1 write: forward it
  }

  SleepClass = S3ClassifySleepWrite (Value16, &mS3State);

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3-SVM: PM1 write port=0x%x size=%u value=0x%x -> "
          "pm1=0x%04x SLP_TYP=%u class=%u armed=%u\n",
          (UINT32)Port, Size, (UINT32)Value, Value16,
          (UINT32)((Value16 >> 10) & 7), SleepClass,
          (UINT32)(mS3State.Armed != 0 ? 1 : 0)));

  if (SleepClass == S3_SLEEP_REFUSE) {
    //
    // DROP: an SLP_EN write whose SLP_TYP matches neither learned value, on a
    // machine whose \_S3 is known or whose scan is untrusted.  Forwarding it
    // could suspend the chipset with the hypervisor armed and the APs parked.
    // The caller advances RIP and resumes the guest.
    //
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3-SVM: REFUSED an SLP_EN write whose SLP_TYP matches "
            "neither the learned \\_S3 nor \\_S5 - dropped, guest resumed under "
            "the hypervisor\n"));
    return EFI_SUCCESS;
  }

  if (SleepClass == S3_SLEEP_S5) {
    UINT64  Efer = AsmReadMsr64 (SVM_MSR_EFER);

    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3-SVM: S5 power-off - clearing EFER.SVME and issuing the "
            "real OUT; the next boot is cold\n"));
    AsmWriteMsr64 (SVM_MSR_EFER, Efer & ~(UINT64)SVM_EFER_SVME);
    switch (Size) {
      case 1:  IoWrite8  (Port, (UINT8)Value);  break;
      case 2:  IoWrite16 (Port, (UINT16)Value); break;
      default: IoWrite32 (Port, (UINT32)Value); break;
    }
    CpuDeadLoop ();
  }

  if (SleepClass == S3_SLEEP_S3) {
    if (mS3State.Armed == 0) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] S3-SVM: disarmed - S3-typed SLP_EN write dropped, guest "
              "resumed under the hypervisor\n"));
      return EFI_SUCCESS;
    }
    //
    // THE S3 PATH.  Publish the stub and let the real OUT reach the chipset.
    // The #VMEXIT is NOT resumed: a package reset destroys EFER.SVME, VM_CR,
    // VM_HSAVE_PA, the debug registers and the host GDTR/IDTR, so there is no
    // architectural "return" to emulate.  On a platform that does not power
    // down, halt - never hand the guest a resumed exit it did not get.
    //
    State = mS3State;
    if (!S3WakeChainPublishEx (&State, S3_WAKE_BACKEND_SVM,
                               S3SvmIdentityPml4 (),
                               (UINT64)SVM_S3_WAKE_CR0,
                               (UINT64)SVM_S3_WAKE_CR4,
                               (UINTN)SvmHostRelocated ((UINTN)S3WakeChainEntry))) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3-SVM: the wake chain refused the S3 write - dropped, "
              "guest resumed under the hypervisor\n"));
      return EFI_SUCCESS;
    }
    switch (Size) {
      case 1:  IoWrite8  (Port, (UINT8)Value);  break;
      case 2:  IoWrite16 (Port, (UINT16)Value); break;
      default: IoWrite32 (Port, (UINT32)Value); break;
    }
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3-SVM: the platform did not suspend after the OUT - "
            "halting (the exit is not resumed)\n"));
    CpuDeadLoop ();
  }

  return EFI_UNSUPPORTED;                   // S3_SLEEP_NONE: forward exactly
}

/**
  Raw COM2 breadcrumb for the finalize step.

  Deliberately not DEBUG: this path runs after ExitBootServices, in guest mode,
  and the question "did this step run at all" must be answerable even when the
  serial library or the state it depends on is the thing that is broken.  One
  byte, no formatting.  COM2 is intercepted, so each byte is one I/O exit the
  handler forwards - cheap and attributable.
**/
STATIC
VOID
SvmS3Mark (
  IN UINT8  Byte
  )
{
  IoWrite8 (0x2F8, Byte);
}

/**
  Final decision point, at ExitBootServices, in the launch guest.
**/
VOID
SvmS3GuestFinalize (
  VOID
  )
{
  SVM_VCPU  *Vcpu;
  UINT8     *Iopm;
  BOOLEAN    Armed;

  SvmS3Mark ('F');                       // finalize entered
  if (mS3Done) {
    SvmS3Mark ('D');                     // already done: silent return path
    return;
  }
  mS3Done = TRUE;

  Vcpu = &gSvmVcpu[0];

  //
  // The AMD-V entry path returns from the driver entry early (its launch is
  // armed in the gate), so the shared entry-time work that the VT-x path does
  // later has NOT run here: the ACPI sleep-state scan (which learns the PM1
  // ports and the \_S3/\_S5 SLP_TYP values) and the FACS cache.  Both are pure
  // memory walks against gST and the ACPI tables, which are still mapped at
  // ExitBootServices, so do them now - before the policy decision and before
  // the launcher regains control.  Idempotent if a later arrangement has
  // already done them.
  //
  Sse42HvAcpiScanAndPatch ();
  SvmS3Mark ('S');                       // ACPI sleep-state scan done
  if (mS3State.WakeChain != 0) {
    S3WakeChainPrepare ();
  }
  SvmS3Mark ('W');                       // FACS cache attempted
  S3GetArmState (&mS3State);
  mS3StateValid = TRUE;
  SvmS3Mark ('G');                       // arm state re-read
  SvmS3Mark ((UINT8)('0' +
             ((mS3State.WakeChain != 0) ? 1 : 0) +
             ((mS3State.WakePagePa != 0) ? 2 : 0) +
             ((mS3State.FacsPa != 0) ? 4 : 0) +
             ((mS3State.NumCpus >= 1) ? 8 : 0)));
  Armed = (BOOLEAN)((mS3State.WakeChain != 0) &&
                    (mS3State.WakePagePa != 0) &&
                    (mS3State.FacsPa != 0) &&
                    (mS3State.NumCpus >= 1));

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3-SVM: finalize - wake chain=%u wake page=0x%lx FACS=0x%lx "
          "cpus=%lu PM1a=0x%x PM1b=0x%x -> %a\n",
          mS3State.WakeChain, mS3State.WakePagePa, mS3State.FacsPa,
          (UINT64)mS3State.NumCpus, mS3State.Pm1aPort, mS3State.Pm1bPort,
          Armed ? "ARMED" : "DISARMED"));

  if (Armed) {
    //
    // Add the learned sleep registers to the BSP's I/O permission map.  The
    // map contents are read on every I/O access (only the VMCB pointer is
    // latched at VMRUN), and this code runs in the guest with the page
    // identity-mapped, so the write takes effect for the guest's next OUT.
    //
    Iopm = Vcpu->Block + SVM_VCPU_IOPM_PAGE * EFI_PAGE_SIZE;
    if (mS3State.Pm1aPort != 0) {
      SvmS3IopmTrapPort (Iopm, (UINT16)mS3State.Pm1aPort);
    }
    if (mS3State.Pm1bPort != 0) {
      SvmS3IopmTrapPort (Iopm, (UINT16)mS3State.Pm1bPort);
    }
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3-SVM: PM1_CNT trapped in the IOPM at 0x%x/0x%x - an "
            "S3-typed OUT will become #VMEXIT(0x7B) and the S3 entry hook will "
            "run\n", mS3State.Pm1aPort, mS3State.Pm1bPort));
  } else {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3-SVM: nothing serviceable to chain to - S3 stays "
            "disarmed and the ACPI policy removes \\_S3\n"));
  }

  SvmS3Mark ((UINT8)(Armed ? 'Y' : 'N'));  // final armed decision
  //
  // S3GetArmState() derives every field, including Armed, from gVmxContext.
  // On this backend gVmxContext[0].S3Armed is never set: the VT-x arm publishes
  // it, the AMD-V path publishes it here.  So the struct's Armed field still
  // says 0 at this point, and a sync that copied the struct now would publish
  // "armed = 0" into the relocated copy - which is exactly what the SLP_EN trap
  // then reads (measured: class=1 armed=0 and a dropped S3 write).  The
  // decision computed above IS the final one; write it back into the state
  // before anything publishes or applies it.
  //
  mS3State.Armed = Armed ? 1u : 0u;
  S3ApplyAcpiPolicy (Armed);
  SvmS3Mark ('P');                       // policy applied

  //
  // This function runs in the ORIGINAL image (the ExitBootServices wrapper),
  // while the SLP_EN trap and the wake entry run from the RELOCATED COPY.  So
  // the final state - including the learned PM1 ports and the park's scalars
  // the wake entry re-parks with - must be published into that copy here.
  //
  SvmHostSyncScalar (&mS3State, sizeof (mS3State));
  SvmHostSyncScalar (&mS3StateValid, sizeof (mS3StateValid));
  SvmHostSyncScalar (&mS3Done, sizeof (mS3Done));
  SvmApS3SyncState ();
  SvmS3Mark ('X');                       // state published into the copy
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3-SVM: arm state published into the relocated copy "
          "(armed=%u PM1a=0x%x PM1b=0x%x wake page=0x%lx)\n",
          (UINT32)(Armed ? 1 : 0), mS3State.Pm1aPort, mS3State.Pm1bPort,
          mS3State.WakePagePa));
}

#else  // !SSE42HV_SVM_LAUNCH

BOOLEAN
SvmS3IsSleepPort (
  IN UINT16  Port
  )
{
  (VOID)Port;
  return FALSE;
}

EFI_STATUS
SvmS3HandleSleepWrite (
  IN OUT VOID    *VcpuVirtual,
  IN OUT VOID    *Guest,
  IN     UINT16   Port,
  IN     UINT32   Size,
  IN     UINT64   Value
  )
{
  (VOID)VcpuVirtual; (VOID)Guest; (VOID)Port; (VOID)Size; (VOID)Value;
  return EFI_UNSUPPORTED;
}

VOID
S3SvmSyncArmState (
  VOID
  )
{
}

BOOLEAN
S3SvmLaunchArmed (
  VOID
  )
{
  return FALSE;
}

BOOLEAN
S3SvmParkReady (
  IN UINTN  NumCpus
  )
{
  (VOID)NumCpus;
  return FALSE;
}

UINT64
S3SvmIdentityPml4 (
  VOID
  )
{
  return 0;
}

BOOLEAN
S3SvmWakeEntry (
  IN UINTN  WakePage
  )
{
  (VOID)WakePage;
  return FALSE;
}

VOID
SvmS3GuestFinalize (
  VOID
  )
{
}

#endif // SSE42HV_SVM_LAUNCH
