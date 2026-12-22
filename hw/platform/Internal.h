/** @file
  Internal shared types used across the SSE4.2 hypervisor.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef __SSE42HV_INTERNAL_H__
#define __SSE42HV_INTERNAL_H__

#include <Uefi.h>

//
// IA32_CR_PAT (0x277) - the page-attribute table MSR.  Missing from this
// checkout's MdePkg Register/Intel/Msr.h; shared by Vmx.c (shadow init) and
// Msr.c (intercept list / shadow I/O).
//
#ifndef MSR_IA32_CR_PAT
#define MSR_IA32_CR_PAT       0x00000277
#endif

//
// Exit-path benchmark hooks (VmxBench.h).  SSE42HV_EXIT_BENCH is 0 in the
// shipped tree, so VMX_BENCH_* expand to nothing; a bench build compiles the
// probes in (tools\build_v35.ps1 -Profile bench).  Included here because every
// instrumented translation unit already includes Internal.h.
//
#include "VmxBench.h"

//
// Instruction-fetch translation cache (FetchCache.c): the emulator's TLB.  The
// invalidation contract that makes it safe is documented in FetchCache.h; the
// cache is enabled only when the processor accepted INVLPG exiting.
//
#include "FetchCache.h"

//
// #UD exit batching (V38).  After a #UD instruction has been emulated, the
// exit handler may emulate the instruction at the updated RIP in place when
// that instruction would also #UD, instead of returning to the guest and
// taking a second exit.  See the long rationale at VmxExitBatchEmulate() in
// VmxExit.c for the exact contract (rollback, faults, TF, interrupt latency).
//
// 0 = off (the shipping default: the V38 measurement in
// docs/V38_EXIT_BATCH.md found the Windows workload has no runs of
// consecutive emulated instructions to batch - every hot emulated instruction
// is followed by a native one - so the feature only adds work).
// 1 = on (measurement builds; tools\build_v38b.ps1 -Batch 1).
//
#ifndef SSE42HV_EXIT_BATCH
#define SSE42HV_EXIT_BATCH  0
#endif

//
// Upper bound on the instructions one exit may emulate.  Bounds both the VMX
// root time an exit can spend and the interrupt delay a batch can introduce
// (an interrupt that arrives while the batch runs stays pending in the LAPIC
// and is delivered at the instruction boundary the batch's VMRESUME creates).
//
#ifndef SSE42HV_EXIT_BATCH_MAX
#define SSE42HV_EXIT_BATCH_MAX  64
#endif

//
// Strict interrupt policy: stop the batch whenever the guest's RFLAGS.IF is 1,
// i.e. allow batching only in interrupt-disabled contexts.  This is
// "architecturally exact" in the strongest reading (no interrupt is delayed at
// all) but it disables the feature in every interruptible OS context, which is
// where the emulated instructions are.  The default keeps batching under IF=1:
// the VM-exit entry runs in VMX root with IF=0 (VmxRootRflags: "a VM exit loads
// RFLAGS with 0x2"), so no interrupt can be delivered anywhere but at the VM
// entry that ends the batch, and the IRR bit stays set until then - the batch
// is one longer instruction to the interrupt controller, not a hidden
// interrupt.
//
#ifndef SSE42HV_EXIT_BATCH_IF1_STOP
#define SSE42HV_EXIT_BATCH_IF1_STOP  0
#endif

//
// One-shot diagnostic for the batching loop: prints, on the first #UD exit of
// each CPU, the state the decision is made from, and on the first rejected
// speculative emulation the status/RIP it was rejected with.  Measurement
// builds only (tools\build_v38b.ps1 -Probe 1); the shipping default is 0.
//
#ifndef SSE42HV_EXIT_BATCH_PROBE
#define SSE42HV_EXIT_BATCH_PROBE  0
#endif

//
// Shadow paging: keep the real guest legal (PG=1, PAE=1, CR3 -> identity)
// while the read shadow reports what the guest asked for.  Needed by guests
// that insist on paging off: legacy boot protocols, the S3 wake AP, and the
// Windows 11 25H2 boot manager's 64->32-bit thunk (WINPE_BLOCKER2_FIX.md).
//

//
// DIAGNOSTIC (bounded): while the PG=0 illusion is armed, intercept #GP as well
// as #UD.  A guest that runs a 32-bit unpaged stub from inside the illusion
// still has its long-mode IDT loaded, so a #GP delivered there finds an invalid
// gate and Bochs loops forever in interrupt() with no VM exit and no trace.
// With this on, the first #GP leaves a full DumpExceptionFault record (bytes,
// GPRs, segment/CR state) in the COM2 log.  It only changes behaviour inside
// the illusion window.  It is what identified the Windows 11 25H2 boot
// manager's 64->32-bit thunk fault; OFF in production because the guest's own
// #GP delivery must not be intercepted.
//
#define SSE42HV_ILLUSION_GP_TRACE  0

//
// DIAGNOSTIC (bounded): single-step the guest for a few instructions when the
// PG=0 illusion arms, using RFLAGS.TF + #DB interception.  Each traced
// instruction is one VM exit that logs RIP + the instruction bytes, so a mode
// switch that ends in a wild branch can be followed instruction by instruction
// without the (30x slower) Bochs debugger.  Bounded per CPU, cleared
// automatically when the budget is spent.  OFF in production: it costs a VM
// exit per guest instruction while armed.
//
#ifndef SSE42HV_STEP_TRACE
#define SSE42HV_STEP_TRACE  0
#endif
#define SSE42HV_STEP_TRACE_COUNT  96

//
// DIAGNOSTIC (campaign "impossible 0xFF"): intercept guest #PF so the
// exception-exit GPR bracket can see the page fault that precedes the
// corruption window.
//
// In the production configuration #PF is deliberately NOT intercepted (see the
// exception-bitmap block in Vmx.c): the CPU delivers a page fault straight to
// the guest's IDT and NO VM exit exists for it.  The hypothesis "our #PF
// re-injection path corrupts a guest GPR" can therefore only be tested with
// this on, because without it HandleException() never sees vector 14 - the
// generic #PF re-injection branch is unreachable in production.  With it on,
// every page fault becomes a reason-0/vector-14 exit and takes exactly that
// branch (CR2 restored from the exit qualification, exception re-injected),
// and the GPR bracket in VmxExit.c compares all sixteen GPRs plus
// RIP/RSP/RFLAGS across the handling.
//
// OFF in production: one VM exit plus a TLB flush per guest page fault.
//
#define SSE42HV_TRAP_GUEST_PF  0

//
// RIG-SPECIFIC DIAGNOSTIC (bounded, one shot): dump the source of the Windows
// OS loader's BIOS-call gate - the three winload.exe globals that feed the
// 64->32-bit thunk's RCX, plus the helper and its caller.  It exists because
// WinPE's boot manager was observed calling the thunk with RCX=0; with this on,
// the null is visible at the global that produced it and not only at the pop.
// Addresses are relative to the image's load base (0x557000 on the WinPE rig;
// see SSE42HV_WINPE_THUNK_BASE in VmxExit.c).  OFF in production: the constants
// are meaningless for any other guest.
//
#define SSE42HV_WINPE_THUNK_SRC  0

//
// POST-EXITBOOTSERVICES HANDOFF TRACE (bounded).
//
// After the OS loader calls ExitBootServices the guest runs a long stretch of
// kernel code before anything of the OS's own reaches a channel we can read.
// On the Windows path the machine simply went quiet there, and "quiet" is
// ambiguous: a wrong handoff target, a kernel that dies before its debugger
// exists, and a kernel that legitimately stops polling all look the same from
// outside.  With this on, the first few VM exits after ExitBootServices are
// printed one line each (exit reason, guest RIP/CS/CR0/CR3/EFER, and for
// exceptions the interruption info/error code/CR2), plus a page-table walk for
// the guest RIP on the first exits and on the first faults.  That is exactly
// the RIP/CR3 consistency check the three mode bugs needed.
//
// Bounded to SSE42HV_POST_EBS_TRACE_LINES lines per boot; DEBUG_ERROR (this
// firmware's mask filters DEBUG_WARN) and only after ExitBootServices, so a
// normal boot is unaffected.
//
// The code is now always compiled in and the decision moved to a RUNTIME switch
// (PcdSse42HvExitDiag, checked by VmxExitArmPostBootTrace), because the question
// it answers - "where exactly does an OS loader stop after ExitBootServices" -
// can only be asked by a firmware the rig built, and a compile-time constant
// forced a second firmware build to ask it.  PcdSse42HvExitDiag is FALSE in
// every shipped profile (Sse42HvDxe.dec), so a production image still prints
// nothing extra; prepare-ovmf.ps1 turns it on for the Linux rig variants.
//
#define SSE42HV_POST_EBS_TRACE        1
#define SSE42HV_POST_EBS_TRACE_LINES  160

//
// AP LAUNCH TRACE (bounded, measurement builds only).
//
// The per-CPU ring keeps the last SSE42HV_AP_TRACE_DEPTH VM exits with the
// state the CR0/CR3/EFER transition logic actually reads: exit reason, guest
// RIP, real CR0, CR0 read shadow, real CR3, guest EFER shadow, ShadowPaging and
// ShadowCr3 (plus the MSR index for MSR accesses and the exit qualification).
// HandleTripleFault dumps it, together with the low-memory pages an AP/OS wake
// trampoline runs from, so a lost SIPI or wake AP can be followed instruction
// by instruction without the (30x slower) Bochs debugger.
//
// OFF in production: 8 VMCS reads per exit plus ~1.5 KiB of ring per CPU.
//
#ifndef SSE42HV_AP_TRACE
#define SSE42HV_AP_TRACE  0
#endif
#define SSE42HV_AP_TRACE_DEPTH  40

//
// The CR0/CR4 guest/host masks every VMX guest launch installs.
//
// PE and PG are HOST-owned: a guest `mov cr0` that changes either bit must
// produce a CR-access exit, because that write is the exit from the PG=0
// illusion (HandleCrAccess installs the deferred CR3, VmxSyncGuestLma derives
// LMA).  With PG unowned the guests' long-mode transition silently does
// nothing: measured on the 2-CPU S3 rig, the wake AP's `mov cr0,0x80050033`
// produced no exit and the CPU ran a 64-bit far jump in a CS.L=1/EFER.LMA=0
// state until it executed data at 0xFF65 (triple fault).
//
// CD/NW stay host-owned for the cache-maintenance reasons VmxSetupVmcsControls
// documents; CR4.OSXSAVE and CR4.VMXE must never reach the hardware.
//
// Defined once and used by VmxSetupVmcsControls (boot), the S3 wake-guest setup
// and the SIPI/VM86 launch, so no launch can drift from the others; pinned by
// the VM86_LAUNCH_MASKS KAT.
//
#define SSE42HV_GUEST_CR0_HOST_MASK \
  ((UINT64)(CR0_PE | CR0_PG | CR0_CD | CR0_NW))
#define SSE42HV_GUEST_CR4_HOST_MASK \
  ((UINT64)(CR4_OSXSAVE | CR4_VMXE))
// DEBUG-BUILD CROSS-CHECKS (bounded, release builds compile them out).
//
// Two startup invariants that are otherwise left to discipline:
//   * COPY SYNC: every field the two-image design requires the relocated copy
//     to see is compared between the original and the copy at ReadyToBoot, so a
//     forgotten VmxHostSyncScalar/publish shows up as a startup line instead of
//     a stale read in the exit path much later.
//   * RIP PROGRESS: every instruction-retiring emulated exit (CPUID, MSR, CR,
//     XSETBV, INVLPG) must advance guest RIP.  A handler that forgets turns
//     into an infinite VM-exit loop that is indistinguishable from a hang; the
//     detector records (RIP, exit reason, qualification) and halts loudly on the
//     Nth identical no-advance repeat.
//
// OFF in the shipped image (the private diagnostic build passes
// -DSSE42HV_DEBUG_CHECKS=1).  Not a behaviour change in a release build.
//
#ifndef SSE42HV_DEBUG_CHECKS
#define SSE42HV_DEBUG_CHECKS  0
#endif
#define SSE42HV_RIP_REPEAT_LIMIT  64

//
// v52 (audit C-1): DIAG-only range assert for the few raw dereferences in the
// exit path whose address is *supposed* to be driver-owned (the identity page
// tables, the AP teardown mailbox, the relocated image).  Every guest-derived
// access must go through the checked accessors instead; if a future edit lets
// a guest-reachable value reach one of these, a DIAG build trips here (loud,
// named) instead of taking a root #PF with a POST code.  Shipped builds
// compile it out, so it costs nothing outside the diagnostic profile.
//
#if SSE42HV_DEBUG_CHECKS
#define VMX_HOST_OWNED_ASSERT(Base, Length) \
  ASSERT (VmxHostRangeIsHostOwned ((UINT64)(UINTN)(Base), (UINT64)(Length)))
#else
#define VMX_HOST_OWNED_ASSERT(Base, Length)  do { } while (0)
#endif


//
// Run a SIPI-initialised AP in virtual-8086 mode instead of interpreting its
// 16-bit code.  A SIPI hands the AP an 8086 environment (CS:IP = vector<<12:0,
// 64 KiB segments, DPL 3), which is exactly VM86; the CPU then executes the
// stub's 16-bit instructions natively and only the privileged transitions
// (lgdt/lidt/mov cr0/int) come back to us as exceptions.
//

//
// Drive an AP's SIPI from the sender side: on a SIPI ICR write the hypervisor
// records the vector and kicks the target AP with an INIT, because a SIPI
// delivered to a CPU in VMX non-root produces no VM exit on this CPU class.
// The AP's HandleInit then runs SipiEmulateAndLaunch on the guaranteed INIT
// exit, instead of waiting for a SIPI exit that never comes.  While the launch
// owns the AP the ICR write is not forwarded, so the AP cannot also start
// natively at the trampoline vector.
//
// ON: the AP enters VM86 at the Linux SIPI vector, runs verify_cpu and the
// 32-bit trampoline, switches to the kernel's page tables under shadow paging,
// and reaches start_secondary.  Verified on the OVMF rig: 40/40 KAT, x2APIC
// OK, S3 ARMED, 'smp: Brought up 1 node, 2 CPUs', /init, resets 0, VM-entry
// failures 0.  Clover keeps its single-CPU xAPIC path (it never reaches
// ReadyToBoot, so the x2APIC handoff and the MADT rewrite do not happen) and
// stays green.  A failed AP launch is contained: SipiEmulateAndLaunch halts
// that AP and HandleTripleFault parks an AP instead of resetting the platform.
//

//
// BSP real-mode thunk emulation.  CloverEFI's BiosVideo/BiosBlockIO still drop
// into 16-bit Real Mode while they are UEFI applications.  A UG-less CPU cannot
// run a guest with CR0.PE=0, so instead of deferring VMXON to ExitBootServices
// (the deferral whose notification is easily lost - which leaves the OS on bare
// metal) we run the thunk in VM86: PE=1/PG=1 on the identity tables, LMA=0,
// RFLAGS.VM=1, flat 16-bit DPL-3 segments.  With this ON the VMX arm no longer
// has to wait for the loader, so it can happen at driver entry.
//
// See docs/PLAN_BSP_VM86_REAL_MODE_THUNKS.md and VmxExit.c's
// VmxEnterVm86RealMode / VmxLeaveVm86RealMode.
//

//
// The shipped image's ONE-SHOT boot milestones (see Sse42HvDxe.dsc,
// PcdDebugPrintErrorLevel).  The real-hardware run has no serial port by
// default, so the release log must carry the lines that attribute the run -
// the backend gate, the KAT summary, the S3 arm/entry and the VMX/launch
// boundary - even though the driver is otherwise ERROR-only.
//
// DEBUG_EVENT is a standard EDK2 level that nothing else in this driver emits;
// it is deliberately NOT DEBUG_INFO, because INFO is used throughout the
// VM-exit path and the v32 measurement in Sse42HvDxe.dsc records that enabling
// ERROR|INFO puts ~9 ms serial writes inside VMX root.  Raising the shipped
// mask to ERROR|EVENT therefore enables ONLY the lines that opt in to this
// level, and no generic INFO/WARN/VERBOSE - and no per-exit trace.
//
#include <Library/DebugLib.h>

#define SSE42HV_DEBUG_MILESTONE  DEBUG_EVENT

//
// Per-VM-exit / per-tick tracing.  Every guest CPUID / RDMSR / external
// interrupt is a VM exit, and the firmware's timer ISR alone costs 8 exits per
// 10 ms tick.  At 115200 baud a ~7 ms DEBUG line per exit is several times the
// tick period, so the ISR can never retire and the guest livelocks with no
// mainline progress.  Set to 0 for a real boot: the exit counter in
// VmxExitAccount() still reports totals and per-reason counts.  Set to 1 only
// to debug a single exit sequence.
//
#define SSE42HV_TRACE_EXITS  0

//
// Raw progress markers on Bochs's port 0xE9 (its debug console, enabled with
// "port_e9_hack: enabled=1").  A single byte is written at each step of the
// per-CPU VMX bring-up, so a hang can be localised even when the emulated
// UART is wedged and DEBUG() output has stopped.
//
// OFF for a production build: an unconditional OUT to a diagnostic port has
// no business in code that ships, and on real hardware 0xE9 is either unused
// or, worse, a board-specific register.  Set to 1 when diagnosing a bring-up
// hang on the Bochs rig; the markers survive in the tree for that purpose.
//
#define SSE42HV_PORT_E9_MARKERS  0

//
// Hypervisor vendor signature reported at CPUID.0x40000000: EBX/ECX/EDX hold
// the 12 little-endian bytes "Sse42HvDxe\0\0".
//
// This is deliberately NOT "KVMKVMKVM" (or any other vendor whose
// paravirtual interface this driver does not implement): Linux keys KVM
// paravirtualisation off those exact 12 bytes, and there are no hypercalls,
// no PV MSRs and no feature bits behind our leaf.  Reporting our own name
// makes a guest take its generic "unknown hypervisor" path instead of
// probing a KVM interface that does not exist.  The leaf itself stays,
// because a guest only needs CPUID.1:ECX[31] plus a well-formed 0x40000000
// leaf to know it is virtualised.  Cpuid.c documents the decision; DxeMain.c
// uses the same macros in its guest-mode self-test.
//
#define SSE42HV_HV_VENDOR_EBX  0x34657353u    // "Sse4"
#define SSE42HV_HV_VENDOR_ECX  0x44764832u    // "2HvD"
#define SSE42HV_HV_VENDOR_EDX  0x00006578u    // "xe\0\0"

//
// KVM vendor signature ("KVMKVMKVM\0\0\0"), reported INSTEAD of the above only
// when PcdSse42HvKvmCompat is on.  The feature word at leaf 0x40000001 stays
// zero in both cases: the vendor string exists solely to make Linux's
// x86_hyper_kvm register kvm_para_available() as its x2apic_available() hook
// (see the long note in Cpuid.c).  DxeMain.c's guest-mode self-test accepts
// whichever of the two signatures the build actually reports.
//
#define SSE42HV_KVM_VENDOR_EBX  0x4B4D564Bu   // "KVMK"
#define SSE42HV_KVM_VENDOR_ECX  0x564B4D56u   // "VMKV"
#define SSE42HV_KVM_VENDOR_EDX  0x0000004Du   // "M\0\0\0"

///
/// Per-CPU guest context.  Each logical processor that we virtualize
/// (BSP + every AP we bring up) gets one of these.  Sized for the
/// Windows 11 25H2 ceiling of 64 logical processors per group.
///
#define SSE42HV_MAX_VCPU  64

//
// 5a: root-mode NMI accounting.  NMI_EXITING only turns an NMI delivered to
// the *guest* into a VM exit; an NMI that arrives while the CPU is already in
// VMX root (i.e. inside any exit handler) is delivered through the root IDT.
// VmxHostNmiHandler (assembly, vector 2 in the root IDT) bumps the count,
// records the interrupted RIP and sets this CPU's pending byte; VmxExitDispatch
// injects the pending NMI into the guest on the next entry where it is legal
// (VmxDeliverPendingRootNmi).  v33: the NMI is no longer dropped - a lost
// WHEA/NMI event is a lost hardware-error report (WHEA_UNCORRECTABLE_ERROR or a
// hung NMI handler), and the firmware routes SMM/ME/IOCHK to LINT1-NMI on this
// CPU class.
//
extern volatile UINT64  gVmxRootNmiCount;
extern volatile UINT64  gVmxRootNmiLastRip;
//
// Per logical CPU: an NMI arrived while this CPU was in VMX root and has not
// yet been delivered to its guest.  Written by VmxHostNmiHandler (assembly),
// cleared by VmxDeliverPendingRootNmi in VmxExit.c.  One byte per CPU so an NMI
// handler that interrupts another CPU's exit cannot touch the wrong slot.
//
extern volatile UINT8   gVmxRootNmiPending[SSE42HV_MAX_VCPU];
#include <Protocol/MpService.h>
#include <Library/UefiBootServicesTableLib.h>
#include "Vmx.h"

///
/// C5 (v0.25.8): VMCS MSR-load/store list entry (SDM Vol 3C 26.4).
/// Each entry is a 16-byte {MSR index, value} pair.  The lists are
/// page-aligned and 4 KiB is plenty; this driver currently arms exactly ONE
/// entry, IA32_EFER (guest EFER on entry, host EFER on exit).  The other
/// guest MSRs are handled by intercept-and-shadow or by their VMCS
/// guest-state fields, not by these lists.
///
/// EFER travels through the lists and NOT through the dedicated VM-entry /
/// VM-exit "load/save IA32_EFER" control trio: the SDM forbids having both at
/// once (VM entry fails with reason 34), so the trio is never requested.
///
typedef struct {
  UINT32  MsrIndex;
  UINT32  Reserved;
  UINT64  MsrValue;
} VMCS_MSR_ENTRY;

//
// V35/JOB2: GUEST_IA32_EFER (VMCS field 0x2806) capability state.
//
// First-gen VT-x (Penryn/Wolfdale - this driver's target) and Bochs's core2
// model do not implement the field at all: a VMREAD is rejected by the
// implementation.  Bochs additionally prints one
//   "VMREAD: not supported field 0x00002806"
// line per rejected access on its own log, and the per-VM86-thunk callers
// (GetGuestBytes / EmulatorGetPagingState) issue it hundreds of thousands of
// times per Windows boot (538,492 of 546,381 lines in a 900 s run), which
// truncated the runs at the log cap.
//
// Every caller already falls back to the software shadow (Ctx->GuestEfer) when
// the read fails, so the access has no value on a part that rejects it.  The
// verdict is taken from the probe VmxSetupVmcsGuest ALREADY performs at every
// VMCS setup (VMWRITE + readback of the field); VmxRead consults it and does
// not issue a read the part is known to reject.  Per CPU, because support can
// differ per VMCS.
//
#define SSE42HV_EFER_FIELD_UNPROBED  0   ///< no verdict yet: issue the access
#define SSE42HV_EFER_FIELD_PRESENT   1   ///< setup probe accepted the field
#define SSE42HV_EFER_FIELD_ABSENT    2   ///< setup probe rejected it: never VMREAD it

typedef struct {
  ///
  /// Physical address of the VMXON region.
  ///
  UINT64                VmxonRegionPhys;
  VOID                  *VmxonRegion;

  ///
  /// Physical address of the VMCS.
  ///
  UINT64                VmcsPhys;
  VOID                  *Vmcs;

  ///
  /// Saved host RFLAGS / CR state we restore on teardown.
  ///
  UINTN                 SavedCr0;
  UINTN                 SavedCr4;
  UINTN                 SavedRflags;

  ///
  /// Bitmaps used by the VMCS (I/O bitmaps, MSR bitmap).  4 KiB each.
  ///
  UINT8                 *MsrBitmap;
  UINT8                 *IoBitmapA;
  UINT8                 *IoBitmapB;

  ///
  /// C5 (v0.25.8): VMCS MSR auto-load/store lists.  Each entry is a
  /// {UINT32 MsrIndex; UINT32 Reserved; UINT64 MsrValue;} pair
  /// (SDM Vol. 3C 26.4 / 26.6).
  ///
  ///   MsrExitStore  - on every VM-exit the CPU writes the current
  ///                   (guest) value of each listed MSR into this list.
  ///   MsrExitLoad   - on every VM-exit the CPU loads each listed MSR
  ///                   from this list into the host.
  ///   MsrEntryLoad  - on every VM-entry the CPU loads each listed MSR
  ///                   from this list into the guest.
  ///
  /// This driver arms exactly one entry, IA32_EFER: the guest EFER is loaded
  /// on entry, the host EFER is restored on exit, and the store list count is
  /// left at 0 (EFER writes are intercepted, so the real value never changes
  /// behind the driver's back).  FS_BASE/GS_BASE/SYSENTER_* use their VMCS
  /// guest-state fields; STAR/LSTAR/FMASK/KERNEL_GS_BASE are written through
  /// to the live MSR by the intercept handler and read back from it.
  ///
  /// EFER is carried ONLY by these lists.  The dedicated
  /// VM_ENTRY_LOAD_IA32_EFER / VM_EXIT_SAVE_IA32_EFER /
  /// VM_EXIT_LOAD_IA32_EFER control trio is never requested: SDM Vol. 3C
  /// 26.4 makes an IA32_EFER list entry invalid while the VM-entry control is
  /// 1, and VM entry fails with reason 34 if both are armed.
  ///
  VMCS_MSR_ENTRY       *MsrExitStore;
  VMCS_MSR_ENTRY       *MsrExitLoad;
  VMCS_MSR_ENTRY       *MsrEntryLoad;
  UINT32                MsrListCount;   ///< same count for all three lists

  ///
  /// Host stack used during VM-exit.  Pre-allocated so the exit handler
  /// has a known-good stack to spill onto.
  ///
  UINT8                 *HostStack;
  UINTN                 HostStackTop;

  ///
  /// Active flag.
  ///
  BOOLEAN               VmxOn;

  ///
  /// WAIT-FOR-SIPI state machine for this logical CPU.
  ///
  /// The OS wakes an AP by sending INIT, then a SIPI (Startup-IPI),
  /// then usually a second SIPI.  Each of those exits to our
  /// dispatcher (reasons 3 and 4).  After the first INIT we put the
  /// AP into WAIT-FOR-SIPI (GUEST_ACTIVITY_STATE = 3); the first SIPI
  /// then transitions the AP to active and sets CS:RIP from the SIPI
  /// vector.  We track the pending state in these two fields so the
  /// dispatcher does not need per-exit bookkeeping in the VMCS itself.
  ///
  BOOLEAN               WaitForSipi;     ///< TRUE between INIT and first SIPI
  UINT8                 SipiVector;      ///< Vector from the most recent SIPI

  // -------------------------------------------------------------------
  // ACPI sleep-state fields (AcpiSleep.c publishes; HandleIoInstruction,
  // DxeMain.c self-test, and S3Resume.c consume).  These were referenced
  // from 4 files but were missing from the struct - added so the driver
  // actually links and the S3 entry/refusal logic compiles.
  // -------------------------------------------------------------------
  //
  // Pm1aCntPort: the FADT PM1a_CNT I/O port (0xB004 on Bochs/OVMF, 0x0604
  // PCD default).  0 means "NOT KNOWN YET" - the context was zeroed and the
  // entry-time ACPI scan deferred before publishing - and NEVER "not armed":
  // the I/O bitmaps are always armed through Sse42HvAcpiGetSleepPort(), whose
  // fallback is the PCD port.  Consumers must resolve the field with
  // Sse42HvAcpiResolveSleepPort() before comparing/trapping it.
  //
  UINT16                Pm1aCntPort;       ///< FADT PM1a_CNT I/O port; 0 = unknown (deferred scan), not "unarmed"
  UINT16                Pm1bCntPort;       ///< FADT PM1b_CNT I/O port; 0 = the FADT has no PM1b control register (v53 F-03)
  BOOLEAN               SleepTrusted;      ///< v53 F-02: TRUE only when the ACPI scan proved the sleep picture (FADT + DSDT + PM1a port)
  UINT8                 S3SlpTyp;           ///< \_S3 SLP_TYP value learned from the DSDT
  BOOLEAN               S3SlpTypValid;      ///< TRUE once mS3SlpTyp was parsed
  BOOLEAN               S3Found;            ///< TRUE if ANY \_S3 definition was seen (even one whose SLP_TYP could not be learned, e.g. Method(\_S3))
  UINT8                 S5SlpTyp;           ///< \_S5 SLP_TYP value
  BOOLEAN               S5SlpTypValid;
  BOOLEAN               S3Armed;            ///< TRUE: dispatch hook armed -> real S3 works.  FALSE: \_S3 removed + S3 writes refused.
  ///
  /// S3 resume path (S3Resume.c) bookkeeping.  Each AP gets a park
  /// slot inside a single <64 KiB reserved page; the S3VmxReArm
  /// callback INIT-SIPI-SIPIs every AP to its slot so the APs come
  /// back under VMX before the OS wake vector runs.
  ///
  //
  // S3 wake chain (legacy firmware with no PI S3 stack - see
  // docs/S3_WAKE_CHAIN_DESIGN.md, milestones M2/M3/M4).
  //
  // Armed when the firmware has NO EFI_S3_SAVE_STATE_PROTOCOL, i.e. when
  // nothing of the PI S3 resume path exists to re-launch the hypervisor.  In
  // that mode the driver owns the platform's wake vector: at the SLP_EN trap it
  // records the OS's FACS waking vector in a reserved wake block, publishes its
  // own stub there instead, and the stub (running after the platform reset)
  // VMXONs and VMLAUNCHes into the OS vector as a VM86 guest.
  //
  // S3WakeChain and S3Armed are independent: the PI path arms S3 through the
  // boot script, this path arms it through the wake block.  Exactly one of them
  // can be active per boot.
  //
  BOOLEAN               S3WakeChain;        ///< TRUE: armed for the FACS-vector wake chain (no PI S3 stack)
  UINT64                S3WakePagePhys;     ///< Physical address of the < 1 MiB wake page (stub + block), 0 = none
  UINT64                S3WakePml4Phys;     ///< Identity PML4 the stub switches to (== gVmxHostBlock.Pml4Phys)
  UINT64                S3WakePdpt32Phys;   ///< 32-bit PAE PDPT the wake VM86 guest runs on (U/S=0 above 1 MiB)
  UINT64                S3FacsPhys;         ///< FACS physical address cached at ReadyToBoot, 0 = not found
  UINT32                S3FacsLength;       ///< FACS length (offset 0x04)
  UINT8                 S3FacsVersion;      ///< FACS version (offset 0x20)
  //
  // Wake-guest bookkeeping (VmxExit.c).  WakeGuestMode marks the OS wake vector
  // as this CPU's guest: the VM86 -> protected-mode transition must CONTINUE
  // FORWARD (the OS builds its own world) instead of restoring a long-mode
  // snapshot, and I/O from the guest must be forwarded (real mode runs at
  // CPL 0).  It stays TRUE for the life of the guest - the OS never returns.
  //
  BOOLEAN               WakeGuestMode;      ///< TRUE while the OS wake vector runs as our guest
  BOOLEAN               WakeVm86Phase;      ///< TRUE while the wake guest is still in VM86
  //
  // RING-0 REAL-MODE VIEW (S3 PI 16-bit FACS transfer).
  //
  // A firmware that hands control to a 16-bit OS waking vector follows the
  // architecture: it clears CR0.PE and then keeps executing privileged
  // instructions (rdmsr/wrmsr on EFER, mov cr4) that are legal in real mode
  // because real mode is CPL 0.  VM86 is not that machine - it substitutes
  // CPL 3, where they #GP - so the transfer must NOT be turned into a VM86
  // guest.  WakeRealMode marks the guest state VmxEnterWakeReal builds:
  // the 16-bit protected-mode guest VmxLeaveWakeGuest already uses for the
  // other direction (PE=1), with a CR0 read shadow that says PE=0.  The CPU
  // executes at CPL 0 with the real PE|PG forced (CR0_FIXED0, no Unrestricted
  // Guest), while `mov r, cr0` returns exactly what the guest wrote.
  //
  // The state cannot model a real-mode SELECTOR by itself - protected mode
  // resolves selectors through the (deliberately emptied) GDT - so a #GP in
  // this phase is routed to VmxWakeRealModeGp, which either hands the far
  // transfer to the wake guest's proven VM86 entry (VmxEnterWakeVm86Vector)
  // or halts.  It is never skipped.
  //
  BOOLEAN               WakeRealMode;       ///< TRUE while the ring-0 real-mode transfer view is live
  //
  // PI S3: set by S3VmxReArm once the BSP is re-launched as a guest, and
  // consumed by the FIRST CR0 write after it.  BootScriptExecutorDxe then
  // either calls AsmTransferControl (FACS.FirmwareWakingVector, a 16-bit real
  // mode entry: `mov cr0` with PE=0) or AsmDisablePaging64 / SwitchStack (a
  // 32/64-bit entry: PE stays 1).  A PE=0 write in this window is that
  // transfer and takes the ring-0 view; anything else clears the flag, so a
  // later firmware thunk still gets the VM86 thunk machinery it needs.
  //
  BOOLEAN               S3WakeTransferArmed;///< TRUE from the PI re-arm to the first post-resume CR0 write
  //
  // V32: TRUE while this CPU's VMCS has PIN_EXTERNAL_INTERRUPT_EXITING and
  // EXIT_CTRL_ACK_INTR_ON_EXIT armed.  Those two are armed ONLY while a VM86
  // phase runs (GuestVm86Mode / SipiVm86Guest / WakeVm86Phase); every other
  // guest mode gets maskable interrupts delivered natively.  The dispatcher
  // tail compares this cached bit with the three phase flags once per exit
  // (a load and an OR - no VMCS access) and calls VmxSetVm86InterruptArming()
  // only when the wanted state changes.  See VmxSetVm86InterruptArming in
  // Vmx.c for why this is safe in long mode.
  //
  BOOLEAN               IntrExitArmed;

  UINT32                ApicId;             ///< xAPIC ID of this logical CPU (from CPUID(1) EBX[31:24])
  BOOLEAN               Present;            ///< TRUE if firmware MP services reported this CPU
  UINT64                ParkVmcsPhys;       ///< Physical address of this CPU's park VMCS (or 0)
  UINT64                ParkSlotAddr;       ///< Physical address of this CPU's 256-byte park slot (or 0)
  UINT64                ParkFlagAddr;       ///< Physical address of the byte the park guest writes 1 to
  UINTN                 S3NumCpus;          ///< Copy of NumCpus at driver entry (S3 path can't query MP services)
  BOOLEAN               ParkRequested;      ///< BSP asked this AP to park before an S3 suspend

  // -------------------------------------------------------------------
  // Batch D (v0.25.10): per-CPU guest MSR shadows.
  //
  // The syscall / segment / control MSRs (EFER, STAR, LSTAR, CSTAR,
  // FMASK, SYSENTER_CS/ESP/EIP, FS_BASE, GS_BASE, KERNEL_GS_BASE,
  // TSC_ADJUST, DEBUGCTL) are NO LONGER pass-through.  A guest WRMSR
  // to any of these used to mutate the host's syscall entry point /
  // segment bases directly, corrupting the host on the next VM-exit.
  //
  // These MSRs now trap (their MSR-bitmap bits are SET in
  // MsrBitmapSetup) and HandleMsrRead/Write route them through these
  // per-CPU shadows.  The VMCS already has guest-state fields for
  // EFER, FS_BASE, GS_BASE, SYSENTER_*; the shadow is the source of
  // truth that gets written to the VMCS field at VM-entry.
  // -------------------------------------------------------------------
  UINT64                GuestEfer;           ///< shadow of IA32_EFER
  UINT64                GuestStar;           ///< shadow of IA32_STAR
  UINT64                GuestLstar;          ///< shadow of IA32_LSTAR
  UINT64                GuestCstar;          ///< shadow of IA32_CSTAR
  UINT64                GuestFmask;          ///< shadow of IA32_FMASK
  UINT64                GuestSysenterCs;    ///< shadow of IA32_SYSENTER_CS
  UINT64                GuestSysenterEsp;   ///< shadow of IA32_SYSENTER_ESP
  UINT64                GuestSysenterEip;   ///< shadow of IA32_SYSENTER_EIP
  UINT64                GuestFsBase;         ///< shadow of IA32_FS_BASE
  UINT64                GuestGsBase;         ///< shadow of IA32_GS_BASE
  UINT64                GuestKernelGsBase;  ///< shadow of IA32_KERNEL_GS_BASE
  UINT64                GuestTscAdjust;     ///< shadow of IA32_TSC_ADJUST  //
  // v33: IA32_TSC writes are honoured through VMX TSC offsetting instead of
  // being dropped.  The guest's TSC is (host TSC + GuestTscOffset), which is
  // exactly what the processor computes in non-root when
  // PROC_USE_TSC_OFFSETTING is armed.  A WRMSR 0x10 to V sets
  // GuestTscOffset = V - host TSC (the host TSC itself is never written); a
  // WRMSR 0x3B to A adds (A - GuestTscAdjust) to it.  TscOffsettingArmed is
  // FALSE on a CPU whose VMX refuses the control - then the writes are
  // dropped and logged loudly instead of silently.
  //
  INT64                 GuestTscOffset;     ///< VMCS TSC_OFFSET for this vCPU
  BOOLEAN               TscOffsettingArmed; ///< PROC_USE_TSC_OFFSETTING is on
  UINT64                GuestDebugCtl;      ///< shadow of IA32_DEBUGCTL
  //
  // v33 (P2.4): machine-check globals, shadowed consistently with MCG_CAP
  // (which reads 0 banks).  See mInterceptMsrs in Msr.c.
  //
  UINT64                GuestMcgStatus;     ///< shadow of IA32_MCG_STATUS
  UINT64                GuestMcgCtrl;       ///< shadow of IA32_MCG_CTRL
  //
  // V38A: host-integrity MSRs that used to pass through to the real hardware.
  //
  // A guest WRMSR to any of these changed the *host's* MSR while the host kept
  // executing on its own page tables / PMU:
  //
  //   PAT              - the host's page tables resolve PTE PAT indices through
  //                      the live IA32_PAT, so a guest write changed the host's
  //                      memory types (write-combining on host data while the
  //                      guest still had it mapped WB, or the reverse).
  //   MISC_ENABLE      - FAST_STRING and the monitor-FSM bit are host-global;
  //                      there is no VMCS host-state field for it, so the guest
  //                      value survived every VM exit.
  //   PERF_GLOBAL_CTRL - enables the architectural PMU counters the host may be
  //                      using; no host-state field is loaded on this CPU class.
  //
  // All three are now intercepted (Msr.c / mInterceptMsrs) and routed through
  // these per-CPU shadows.  The host's own MSR is NEVER written, so the host
  // value is intact at every VM exit by construction.  See the long comment on
  // the intercept list for the residual MTRR pass-through threat.
  //
  UINT64                GuestPat;           ///< shadow of IA32_CR_PAT (0x277)
  UINT64                GuestMiscEnable;    ///< shadow of IA32_MISC_ENABLE (0x1A0)
  UINT64                GuestPerfGlobalCtrl;///< shadow of IA32_PERF_GLOBAL_CTRL (0x38F)

  BOOLEAN               ShadowPaging;      ///< guest believes CR0.PG=0
  UINT64                ShadowCr3;         ///< CR3 to install when it re-enables PG

  //
  // BSP real-mode thunk emulation (PcdSse42HvVm86RealModeThunks).  While a
  // firmware thunk runs in VM86 we must be able to put the long-mode state back
  // exactly as it was, so snapshot everything the transition rewrites.
  //
  BOOLEAN               GuestVm86Mode;     ///< TRUE while a real-mode thunk runs
  //
  // Nested protected mode inside a firmware thunk (PcdSse42HvThunkNestedPm).
  //
  // A real BIOS handler is not required to stay in real mode: SeaBIOS's INT 13h
  // entry stub runs transition32 (LIDT/LGDT/`mov cr0` PE=1 with PG=0), executes
  // its 32-bit flat C handler, and comes back through transition16
  // (`mov cr0` PE=0).  The thunk model therefore treats the thunk guest as a
  // small machine that may switch between VM86 and 32-bit protected mode with
  // paging off at ANY point, and models each switch:
  //
  //   ThunkGuest : a thunk guest exists (set by VmxEnterVm86RealMode, cleared
  //                only when the guest leaves the thunk for its caller).
  //   ThunkPm    : the thunk guest is currently in the nested protected-mode
  //                phase (RFLAGS.VM=0, its own GDT/IDT live, PG=0 view kept by
  //                the identity map).
  //   GuestVm86Mode stays "the thunk guest is in VM86" (Disjoint from ThunkPm).
  //
  // The two shadow-paging fields below make the whole thunk TRANSPARENT to the
  // caller's PG=0 illusion: VmxEnterThunkPm arms the illusion (the nested PM
  // guest must see PG=0 while the real CR0 keeps PG=1), and the completion
  // paths put the caller's bookkeeping back exactly as they found it.
  //
  BOOLEAN               ThunkGuest;        ///< a thunk guest exists (VM86 or nested PM)
  BOOLEAN               ThunkPm;           ///< thunk guest is in the nested PM phase
  BOOLEAN               ThunkSavedShadowPaging;
  UINT64                ThunkSavedShadowCr3;
  //
  // The CR0 the CALLER saw immediately before it cleared PE, i.e. exactly what
  // EDK2's Thunk16 saved with its entry-time `mov rax, cr0` and writes back in
  // its epilogue.  It is NOT Vm86SavedGuestCr0: that field is read after the
  // same VM exit already mirrored the PE=0 write into the read shadow, so it
  // holds the *new* value (PE=0/PG=0) and would make the epilogue's
  // PG=1 write look like a paging transition instead of the thunk returning.
  //
  UINT64                ThunkCallerCr0;
  UINT64                ThunkPmEntryCr0;   ///< CR0 the guest wrote on the last VM86->PM switch
  UINT64                ThunkPmEntryRip;
  UINT64                ThunkVm86EntryRip; ///< RIP at the last thunk VM86 entry
  UINT32                ThunkVm86Entries;  ///< transitions: VM86 entered
  UINT32                ThunkPmEntries;    ///< transitions: left VM86 for the nested PM
  UINT32                ThunkVm86Returns;  ///< transitions: nested PM -> VM86
  UINT32                ThunkReturnCount;  ///< transitions: thunk returned to its caller
  UINT32                ThunkRejects;      ///< transitions refused (fail-closed)
  UINT8                 ThunkPostedMask;   ///< POST codes already emitted (first hit each)
  //
  // TRUE while a SIPI trampoline runs as a VM86 guest programmed by
  // SipiSetupVm86Guest (the sender-side AP launch).  This is intentionally NOT
  // GuestVm86Mode: the firmware-thunk semantics (skip LGDT/LIDT, forward I/O,
  // park HLT) must stay off for the SIPI stub, while the dispatcher's generic
  // "shadow -> VMCS" write-back must be suppressed because every handler on
  // this path writes the VMCS directly (a VM86 guest's RIP is an EIP offset,
  // and the `mov cr0` that leaves VM86 also clears RFLAGS.VM).
  //
  BOOLEAN               SipiVm86Guest;
  UINT64                Vm86SavedCr0;      ///< real CR0 at the CR0.PE=0 write
  UINT64                Vm86SavedCr4;      ///< real CR4 at the CR0.PE=0 write
  UINT64                Vm86SavedCr3;      ///< real CR3 at the CR0.PE=0 write
  //
  // The guest-VISIBLE (read-shadow) CR0/CR4 at the same instant.  They differ
  // from Vm86SavedCr0/Cr4 whenever the PG=0 illusion is armed: the real VMCS
  // fields then carry the forced PE|PG / PAE bits that VM entry requires,
  // while the read shadows carry what the guest actually wrote.  Restoring the
  // real fields from the real snapshot is correct; restoring the READ SHADOWS
  // from it is not, so the leave path uses these instead.
  //
  UINT64                Vm86SavedGuestCr0;
  UINT64                Vm86SavedGuestCr4;
  UINT64                Vm86SavedEfer;     ///< EFER before LME was cleared
  UINT64                Vm86SavedRip;      ///< long-mode resume RIP
  UINT64                Vm86SavedRsp;
  UINT64                Vm86SavedRflags;
  UINT64                Vm86SavedCsBase;
  UINTN                Vm86SavedCsSel;
  UINTN                Vm86SavedCsAr;
  UINTN                Vm86SavedCsLimit;
  UINTN                Vm86SavedSsSel;
  UINTN                Vm86SavedSsAr;
  UINTN                Vm86SavedSsLimit;
  UINT64                Vm86SavedSsBase;
  UINTN                Vm86SavedDsSel;
  UINTN                Vm86SavedDsAr;
  UINTN                Vm86SavedDsLimit;
  UINT64                Vm86SavedDsBase;
  UINTN                Vm86SavedEsSel;
  UINTN                Vm86SavedEsAr;
  UINTN                Vm86SavedEsLimit;
  UINT64                Vm86SavedEsBase;
  UINTN                Vm86SavedFsSel;
  UINTN                Vm86SavedFsAr;
  UINTN                Vm86SavedFsLimit;
  UINT64                Vm86SavedFsBase;
  UINTN                Vm86SavedGsSel;
  UINTN                Vm86SavedGsAr;
  UINTN                Vm86SavedGsLimit;
  UINT64                Vm86SavedGsBase;
  UINTN                Vm86SavedEntryCtls;
  UINT64                Vm86SavedGdtrBase;  ///< long-mode tables restored on leave
  UINTN                Vm86SavedGdtrLimit;
  UINT64                Vm86SavedIdtrBase;
  UINTN                Vm86SavedIdtrLimit;
  //
  // The VM86 entry paths program TR themselves instead of inheriting the
  // firmware's (VmxSetupVmcsGuest normally installs the hypervisor's own busy
  // TSS).  VmxLeaveVm86RealMode puts the snapshot back, so the long-mode guest
  // sees exactly the TR it had.
  //
  UINTN                 Vm86SavedTrSel;
  UINT64                Vm86SavedTrBase;
  UINTN                 Vm86SavedTrLimit;
  UINTN                 Vm86SavedTrAr;
  //
  // TRUE when CR4.VME survived the CR4_FIXED1 mask on VM86 entry - verified by
  // reading CR4 back, because the mask is silent.  With VME the CPU vectors
  // `INT n` through the V86 IVT itself; without it every INT n is a #GP and
  // HandleVm86Privileged has to emulate the vectoring.
  //
  BOOLEAN               Vm86Vme;
  //
  // VM86 HLT park.
  //
  // A VM86 guest's HLT is privileged (it #GPs), and the halt cannot be modelled
  // with the HLT activity state directly: VM entry requires SS.DPL == 0 for that
  // state (SDM Vol. 3C 26.3.1.5) while the VM86 guest-state checks require every
  // segment's access rights to be exactly 0xF3 (DPL 3).  So a halted thunk is
  // parked with RFLAGS.VM cleared and CS/SS temporarily promoted to ring-0
  // code/data segments at the same bases, limits and RIP/RSP - nothing executes
  // in that state - and these fields hold what the wake-up exit must put back.
  //
  BOOLEAN               Vm86HaltParked;   ///< CPU is parked in the HLT state
  UINT64                Vm86HaltRflags;   ///< RFLAGS at the HLT (VM=1, VIF...)
  UINT64                Vm86HaltRsp;      ///< 16-bit SP at the HLT
  //
  // Number of CONSECUTIVE HLTs retired as no-ops because the VM86 thunk had no
  // interrupt enable (IF=0 and VIF=0): a real HLT in that state can never be
  // woken (only SMI/NMI, which the VM86 emulation cannot inject), so parking
  // would hang the BIOS call forever.  Reset when the HLT parks (IF/VIF=1), on
  // VM86 enter/leave, and by the per-CPU context zeroing.  Used by the bounded
  // skip report ("HLT storm") and pinned by VmxVm86HltPolicySelfTest.
  //
  UINT32                Vm86HltNoopCount;
  //
  // Descriptor tables as the *guest* believes them.  A VM86 guest has no
  // descriptor tables (its vectors are the real-mode IVT at 0), so the
  // hardware GDTR/IDTR stay at 0/0xFFFF while the guest is in VM86.  LGDT and
  // LIDT are still recorded here and SGDT/SIDT report them back, so the guest
  // sees exactly what it wrote instead of noticing that its writes vanished.
  //
  UINT64                Vm86ShadowGdtrBase;
  UINTN                 Vm86ShadowGdtrLimit;
  UINT64                Vm86ShadowIdtrBase;
  UINTN                 Vm86ShadowIdtrLimit;
  //
  // Inter-processor interrupt state, driven from the *sender* side (ICR writes)
  // because on this CPU class a SIPI delivered to a CPU already in VMX non-root
  // is not modelled as a VM exit, so the target's own view is incomplete.
  //
  // An INIT *does* produce a VM exit on the target, so the sender uses it as the
  // reliable wake-up: after recording a SIPI it kicks the target AP with an INIT
  // (see the ICR path in Msr.c), and the target's HandleInit runs the SIPI
  // trampoline through Sipi.c on that guaranteed exit.
  //
  // AP_STATE:
  //   0 idle        - no INIT/SIPI seen
  //   1 wait-sipi   - INIT recorded by the sender; the target is halted
  //   2 sipi-seen   - SIPI recorded and the INIT kick is on its way; the
  //                   trampoline at vector<<12 must run
  //   3 launched    - the target has already run SipiEmulateAndLaunch
  //
  // The sender CPU writes 1/2 and the target CPU advances 2 -> 3, so the fields
  // are 32-bit and only touched with the Interlocked* helpers: the transition
  // that decides who launches (2 -> 3) must not be observed half-way, and a
  // SIPI VM exit racing the sender's INIT kick must not launch the AP twice.
  //
  volatile UINT32       ApState;
  volatile UINT32       ApLastSipiVector;
  //
  // Counts INIT exits this CPU has taken (incremented by HandleInit on the CPU
  // itself).  The cold-boot self-start path uses it to prove that a
  // self-started AP actually wakes on an INIT before the driver advertises it:
  // a parked non-root CPU that cannot be woken would otherwise be advertised
  // to the OS and then fail its SMP bring-up.
  //
  volatile UINT32       InitAckCount;
  //
  // V40: INIT-exit evidence is DEFERRED, because the INIT exit is the one path
  // where a blocking debug write is a correctness bug.  The OS sends the
  // matching SIPI tens of microseconds after the INIT, and while HandleInit
  // runs this CPU is in VMX root with activity state ACTIVE, so a SIPI that
  // arrives before the re-park VM entry is dropped by the processor and the AP
  // never comes back.  The serial debug transport costs ~87 us per character at
  // 115200 baud; the two bounded INFO lines plus the periodic heartbeat cover
  // >100 ms in a diagnostic build and deterministically lost both SIPIs
  // (measured, v39w1: CPU1 parked, never relaunched; prod, where INFO is
  // filtered, relaunched on the first SIPI).  HandleInit therefore records what
  // it saw here and the next heartbeat of a NON-INIT exit drains it.
  //
  // InitLogKind: 0 none, 1 blocked-in-park (ApFreshLaunch), 2 live 3 -> 1
  // re-park, 3 generic INIT park, 4 INIT while already parked (no-op).
  // InitLogFlags: bit0 WaitForSipi, bit1 SipiPark, bit2 ApFreshLaunch.
  //
  volatile UINT32       InitLogKind;
  volatile UINT32       InitLogState;
  volatile UINT32       InitLogFlags;
  //
  // Cold-boot AP self-start and its WAIT_FOR_SIPI park.
  //
  // A CPU the firmware never started is brought up by the BSP's own
  // INIT-SIPI-SIPI into S3ApStartStubTemplate (S3Resume.c).  The stub enters
  // long mode in the BSP's environment and runs the normal ApVmxEntry, so the
  // AP VMXONs and VMLAUNCHes itself.  Because SelfStarted is set, the launch
  // enters the guest in the WAIT_FOR_SIPI activity state instead of ACTIVE:
  // that is the state the INIT-SIPI protocol is built around.  The AP executes
  // nothing until a SIPI arrives, and that SIPI is delivered as a reason-4 VM
  // exit which HandleSipi turns into the OS trampoline launch.  HLT is the
  // wrong park for a self-started AP: it depends on INIT being delivered to a
  // halted non-root CPU, which is a different transition and is masked on
  // implementations that take the architectural route through WAIT_FOR_SIPI.
  //
  // SelfStartPhase is the BSP<->AP handshake for the start itself:
  //   0 = idle, 1 = VMX is up on the AP and the launch is imminent (written by
  //   ApVmxEntry on the AP), 2 = the AP's VMX bring-up or launch failed (the
  //   AP is parked in VMX root and must never be advertised).
  //
  // The gate then proves the park end to end before the CPU is advertised:
  // the BSP raises ProbeSipiPending and sends one SIPI at SelfStartVector; a
  // CPU really parked in WAIT_FOR_SIPI takes the reason-4 exit, HandleSipi
  // bumps SipiAckCount, re-parks it and clears the flag.  No ack within the
  // bound means the CPU is left out of the MP map and the MADT.
  //
  BOOLEAN               SelfStarted;      ///< started by Sse42HvApSelfStart, not MP services
  BOOLEAN               SipiPark;         ///< parked in WAIT_FOR_SIPI; start it with a SIPI
  UINT8                 SelfStartVector;  ///< SIPI vector of the self-start stub page
  volatile UINT32       SelfStartPhase;   ///< 0 idle, 1 VMX ready, 2 failed
  volatile UINT32       ProbeSipiPending; ///< the BSP's SIPI readiness probe is in flight
  volatile UINT32       SipiAckCount;     ///< reason-4 exits taken while parked (probe ack)
  //
  // TRUE from a SIPI launch out of the WAIT_FOR_SIPI park until the first VM
  // exit taken afterwards.  An INIT received while a processor is in the
  // wait-for-SIPI state is blocked there: it neither resets the processor nor
  // leaves the state (the SIPI is the only event that does), so it must not be
  // replayed as a reset once the SIPI has started the CPU.  An implementation
  // that latches the masked INIT event anyway (Bochs does: signal_event() sets
  // pending_event even while the event is masked) delivers it as the first exit
  // after the launch.  HandleInit uses this flag to distinguish that blocked
  // INIT from a live INIT aimed at a running AP (V24-2); the dispatcher clears
  // it on any other exit, so only the immediate post-launch one is treated as
  // stale.
  //
  BOOLEAN               ApFreshLaunch;
  //
  // V28: firmware-started AP HLT park.
  //
  // A CPU the firmware started (EFI_MP_SERVICES, not our self-start) is left by
  // the firmware's AP idle loop in the HLT activity state: MpInitLib's
  // PlaceAPInHltLoop is `cli; hlt`, and after ExitBootServices the relocated
  // AsmRelocateApLoop HLT loop is the same shape.  That park is fatal to a
  // rapid INIT-then-SIPI on an implementation whose SIPI delivery only acts on
  // a CPU in WAIT_FOR_SIPI (Bochs deliver_SIPI): the AP takes the INIT VM exit
  // and is still in VMX root inside HandleInit when the SIPI arrives, so the
  // SIPI is dropped.  Measured: OVMF + xAPIC + Linux lost CPU1 deterministically
  // (7/7 runs, "reason 4 = 0", "CPU1 failed to report alive state") while the
  // same guest's INIT-SIPI starts a self-started AP parked in WAIT_FOR_SIPI.
  //
  // Fix: arm HLT exiting on the firmware AP's VMCS (ApHltWatch) and let
  // HandleHlt turn an interrupt-disabled HLT into the cold-boot park shape
  // (WAIT_FOR_SIPI + SipiPark + WaitForSipi).  The BSP is never armed: its idle
  // is `sti; hlt`, and arming HLT exiting there turns every idle into an exit
  // (the earlier global-HLT-exit attempt made the machine go silent).
  //
  // An interrupt-enabled HLT is an OS idle wait, not a firmware park: it must
  // stay in the HLT activity state so a maskable interrupt can wake it.  The
  // first such HLT disarms the trap for that CPU (ApHltIdleSeen).
  //
  BOOLEAN               ApHltWatch;       ///< HLT exiting armed to park this AP
  BOOLEAN               ApHltIdleSeen;    ///< first IF=1 HLT seen; trap disarmed
  //
  // V34 (audit 2.1): the HLT-park watch is a FIRMWARE-lifetime tool and it is
  // retired for good the moment this CPU is launched into guest code by the
  // OS (or by the firmware acting for the OS).  Before v34 nothing ever
  // disarmed it: HandleSipi / SipiEmulateAndLaunch launched the AP with
  // ApHltWatch still TRUE and HLT exiting still set, so the first `cli; hlt`
  // the OS itself executed on that AP (KeBugCheckEx's HalStopOtherProcessors,
  // processor parking/sleep, some idle/DPC paths) was still converted into the
  // firmware WAIT_FOR_SIPI park: GUEST_ACTIVITY_STATE=WAIT_FOR_SIPI, ApState=0,
  // SipiPark=TRUE - the CPU silently disappears and only an INIT+SIPI can
  // bring it back.  A vanished AP is exactly an IPI timeout
  // (CLOCK_WATCHDOG_TIMEOUT) or a scheduler deadlock later, with no defect in
  // any single exit path.  Once retired, VmxArmApHltExiting refuses to re-arm
  // it, VmxApHltParkToWaitForSipi refuses to park, and the OS's HLT behaves
  // architecturally (HLT activity state, woken by any delivered interrupt).
  //
  BOOLEAN               ApHltWatchRetired; ///< OS owns this CPU; never HLT-park it again
  //
  // S3 PI (docs/S3_PI_16BIT_TRANSFER.md section 7.5): this AP was started by
  // the FIRMWARE's own S3-resume MP wake - the INIT-SIPI-SIPI PeiMpLib's
  // NotifyOnEndOfS3Resume sends after S3VmxReArm relaunched the BSP and before
  // the wake-vector transfer.  The AP runs the firmware's relocated loop
  // (AsmRelocateApLoopGenericStart), which decrements the firmware's
  // mNumberToFinish, installs the FIRMWARE's AP page table with `mov cr3` and
  // then idles in `cli; monitor; mwait` (MwaitSupport=1 on this CPU).
  //
  // That page table (and the AP stack beside it) is transient firmware memory
  // allocated by the S3-resume PEI; the resumed OS does not own it and its
  // contents are not guaranteed to survive.  Leaving the AP halted natively
  // under that table makes its first post-resume instruction fetch a fault
  // the firmware IDT cannot take (measured: triple fault at the MWAIT wake
  // RIP with CR3[0]=0 - the page table was gone).  So a firmware AP's first
  // HLT/MWAIT is converted into the WAIT_FOR_SIPI park instead: the CPU stays
  // a live, virtualized, non-executing CPU, its guest-visible state is exactly
  // what the firmware's loop produced (CR3 included), and the OS's own
  // INIT-SIPI-SIPI claims it through the ordinary path.  The firmware's wait
  // is already satisfied - the `lock dec` precedes the `mov cr3`.
  //
  // Set at the firmware SIPI launch (SipiEmulateAndLaunch, while the BSP's
  // S3WakeTransferArmed window is open) and consumed by VmxParkS3FirmwareAp.
  //
  BOOLEAN               S3FirmwareAp;     ///< firmware S3-resume AP; park its first HLT/MWAIT
  volatile UINT32       HltExitCount;     ///< HLT VM exits taken on this CPU
  volatile UINT32       ApHltParkCount;   ///< HLT exits converted to WAIT_FOR_SIPI
  //
  // V35/JOB2: GUEST_IA32_EFER field capability, set by the setup probe in
  // VmxSetupVmcsGuest and honoured by VmxRead.  See the SSE42HV_EFER_FIELD_*
  // comment above this struct: 0 = not probed (issue the access), 1 = present,
  // 2 = rejected (skip it; every caller uses the GuestEfer shadow).
  //
  UINT8                 EferFieldState;   ///< SSE42HV_EFER_FIELD_* verdict
} VMX_CPU_CONTEXT;

extern VMX_CPU_CONTEXT  gVmxContext[SSE42HV_MAX_VCPU];

/**
  Called from VmxExitAsm.S when VMRESUME returns (i.e. the VM entry was
  rejected).  Logs the VM-instruction-error and the guest state, then returns to
  the halt loop.  A silent root-mode halt is impossible to diagnose otherwise.
**/
VOID
EFIAPI
VmxResumeFailure (
  VOID
  );

/**
  V34 (audit 2.8): VMX-root #PF sink.  Implemented in VmxExit.c and reached
  from VmxHostPfHandler (root IDT vector 14, VmxExitAsm.S).  Records CR2 and
  the interrupted RIP, then stops: a root page fault must never be a silent
  dead vCPU.
**/
VOID
EFIAPI
VmxHostPageFaultFatal (
  IN UINT64  Cr2,
  IN UINT64  Rip
  );

//
// Root-mode fatal sink: VmxExitAsm.S calls it from the host #GP / generic
// exception stubs with Rip in RCX, ErrorCode in RDX and Vector in R8, i.e.
// EFIAPI (MS x64) on every toolchain.  It had no prototype and no EFIAPI
// annotation before; that compiled cleanly and would have read SysV
// registers on a GCC build.  Keep both the prototype and the assertion.
//
VOID
EFIAPI
VmxRootFatalException (
  IN UINT64  Rip,
  IN UINT64  ErrorCode,
  IN UINT32  Vector
  );

//
// v48 (audit M-08 / F-09): the handler is reached from hand-written assembly
// (VmxHostPfHandler in VmxExitAsm.S), so its calling convention is part of the
// asm/C contract, not an implementation detail.  It MUST be EFIAPI: on the
// CLANGPDB x64 build (MS ABI) arguments arrive in RCX/RDX; a plain SysV
// declaration makes the diagnostic print whatever RDI/RSI happened to hold.
// The assembly was changed to pass RCX/RDX and reserve the 32-byte shadow
// space, and this assertion makes a future edit that drops EFIAPI a build
// error instead of a garbled fatal line.
//
#if defined (__GNUC__) || defined (__clang__)
typedef VOID (EFIAPI *VMX_PF_FATAL_ABI) (UINT64, UINT64);
STATIC_ASSERT (
  __builtin_types_compatible_p (__typeof__ (&VmxHostPageFaultFatal),
                                VMX_PF_FATAL_ABI),
  "VmxHostPageFaultFatal must be EFIAPI (MS x64 ABI): VmxExitAsm.S passes "
  "CR2/RIP in RCX/RDX"
  );

typedef VOID (EFIAPI *VMX_ROOT_FATAL_ABI) (UINT64, UINT64, UINT32);
STATIC_ASSERT (
  __builtin_types_compatible_p (__typeof__ (&VmxRootFatalException),
                                VMX_ROOT_FATAL_ABI),
  "VmxRootFatalException must be EFIAPI (MS x64 ABI): VmxExitAsm.S passes "
  "Rip/ErrorCode/Vector in RCX/RDX/R8"
  );
#endif

//
// ASM helpers - implemented in VmxAsm.S / VmxAsm.asm.  These return
// standard VMX instruction error codes (0 = success).
//
UINT32
AsmVmxon (
  UINT64  RegionPhys
  );

UINT32
AsmVmxoff (
  VOID
  );

UINT32
AsmVmptrld (
  UINT64  VmcsPhys
  );

UINT32
AsmVmptrst (
  UINT64  *VmcsPhysPtr
  );

UINT32
AsmVmclear (
  UINT64  VmcsPhys
  );

UINT32
AsmVmlaunch (
  VOID
  );

UINT32
AsmVmresume (
  VOID
  );

UINT32
AsmVmread (
  UINT64  Field,
  UINT64  *Value
  );

UINT32
AsmVmwrite (
  UINT64  Field,
  UINT64  Value
  );

UINT32
AsmVmfunc (
  UINT32  EptpIndex
  );

//
// AsmVmxLaunchTrampoline: capture caller's RIP/RSP/RFLAGS and pass them to
// VmxLaunchGuestForCpu(CpuIndex, GuestRip, GuestRsp, GuestRflags).  On a
// successful VMLAUNCH this does not return.
//
// C ABI: this prototype deliberately has NO EFIAPI, so each caller uses the
// compiler's *default* integer calling convention and the build selects the
// matching assembly variant:
//   * MS x64 (rcx, rdx, r8, r9) - VmxAsm_ms.S, selected by VmxAsmAbi.h when
//     the toolchain is MSVC/clang-cl or a GNU compiler targeting Windows.
//     This is the driver's CLANGPDB build, so CpuIndex arrives in RCX.
//   * SysV AMD64 (rdi, rsi, rdx, rcx) - VmxAsm_sysv.S, selected otherwise
//     (GCC/clang on ELF), with CpuIndex in RDI.
// Both .S files are listed in the INF and each asserts the single value of
// SSE42HV_ASM_ABI, so exactly one emits symbols and an unknown toolchain is
// a compile-time #error.  See docs/ASM_ABI.md.
//
// Do NOT add EFIAPI here.  On a SysV build EFIAPI forces ms_abi (CpuIndex in
// rcx) while VmxAsm_sysv.S reads rdi - exactly the v0.22.2 mismatch that made
// every launch fail.  (On the CLANGPDB/MS build EFIAPI happens to be ms_abi
// too, so it would be a no-op there and conceal the problem.)  EFIAPI is only
// correct for helpers whose callee is EFIAPI on every ABI, e.g. the ones
// called from VmxExitAsm.S.
//
// NOTE: the captured values used to flow through the gLaunchRip /
// gLaunchRsp / gLaunchRflags BSS arrays, but the `movabs $sym`
// accesses (driver built with -mcmodel=large without -fpie) emitted
// IMAGE_REL_BASED_DIR64 relocations the PE loader did not apply
// reliably inside Bochs's OVMF - the writes landed at the wrong
// address and VmxLaunchGuestForCpu saw CpuIndex=garbage.  Passing
// them as register args removes every absolute reference from the
// launch path.
//
EFI_STATUS
AsmVmxLaunchTrampoline (
  UINTN  CpuIndex
  );

//
// Higher-level helpers.
//
// VmxInitialize / VmxLaunchGuest operate on the BSP (CPU index 0) and
// are kept for the existing call sites.  The *ForCpu variants are the
// parameterized cores: pass the logical-CPU index of the processor
// being brought up (0 = BSP, 1..N-1 = APs).  The index selects the
// slot in gVmxContext[] and is also the index the VM-exit trampoline
// computes via CPUID leaf 0xB to find this CPU's gGuest slot.
//
EFI_STATUS
VmxInitialize (
  VOID
  );

EFI_STATUS
VmxInitializeForCpu (
  UINTN  CpuIndex
  );

EFI_STATUS
VmxTeardown (
  VOID
  );

//
// H1 (v0.25.9): per-CPU teardown core.  Frees the allocations for the
// given CPU index; when IssueVmxOff is TRUE (called on the CPU itself)
// also issues VMXOFF + CR4 restore.  Used by the AP bring-up sweep to
// release stale VMX state on APs that initialised but failed to launch.
//
EFI_STATUS
VmxTeardownCpu (
  UINTN    CpuIndex,
  BOOLEAN  IssueVmxOff
  );

VOID
VmxSetGuestEfer (
  IN VMX_CPU_CONTEXT  *Ctx,
  IN UINT64            Efer
  );

//
// Recompute the VM-entry MSR-load value for IA32_EFER from the shadow.  Must be
// called whenever Ctx->ShadowPaging flips: while the PG=0 illusion is armed the
// real CR0.PG is forced to 1, so the loadable EFER must not carry LME/LMA (the
// processor fails the entry with reason 34 otherwise).
//
VOID
VmxRefreshEferMsrList (
  IN VMX_CPU_CONTEXT  *Ctx
  );

//
// EFER.LMA is read-only architecturally: hardware derives it from CR0.PG and
// EFER.LME.  This returns the LMA bit those two inputs imply (0 or EFER_LMA).
//
UINT64
VmxDeriveGuestLma (
  IN UINT64  GuestCr0,
  IN UINT64  GuestEfer
  );

//
// V35/JOB2: pure self-test of the EFER shadow fallback that replaces the
// GUEST_IA32_EFER VMREAD on parts that reject the field: the PG=0 illusion
// mask (LME/LMA must not be loaded while CR0.PG is forced on) and the promise
// that the shadow itself keeps the guest's bits.  TRUE = pass.
//
BOOLEAN
VmxEferFallbackSelfTest (
  VOID
  );

//
// Re-derive Ctx->GuestEfer's LMA bit from the CURRENT CPU's VMCS_GUEST_CR0
// (the CR0 the CPU will actually load at VM entry, PG included) and EFER.LME,
// and update the shadow + VM-entry MSR-load list when it changed.  Ctx must be
// the current CPU's context: the CR0 is read from the current VMCS.
//
VOID
VmxSyncGuestLma (
  IN VMX_CPU_CONTEXT  *Ctx
  );

VOID
VmxEnableEferMsrLists (
  IN VMX_CPU_CONTEXT  *Ctx
  );

//
// V41/P2: IA32_CR_PAT rides the same VM-entry/VM-exit MSR-load lists as EFER.
// The guest's PAT shadow is loaded at VM entry and the host's PAT is restored
// at VM exit, so guest PAT indices 4..7 (and index 1 on Windows, which
// programs WC there) really take effect for guest accesses while root mode
// keeps its own memory types.  List layout: [0] EFER, [1] PAT.
//
#define SSE42HV_VMX_MSR_LIST_EFER  0
#define SSE42HV_VMX_MSR_LIST_PAT   1
#define SSE42HV_VMX_MSR_LIST_COUNT 2
#define SSE42HV_MSR_IA32_CR_PAT    0x00000277u

VOID
VmxRefreshPatMsrList (
  IN VMX_CPU_CONTEXT  *Ctx
  );

/**
  Arm or disarm the external-interrupt VM-exit path for the CURRENT CPU's
  loaded VMCS (V32).

  External-interrupt exiting (PIN_EXTERNAL_INTERRUPT_EXITING) and
  ACK_INTR_ON_EXIT together exist for exactly one guest mode: VM86, where the
  vector must be delivered through the real-mode IVT by software.  In long
  mode and in 16/32-bit protected (compatibility) mode the processor delivers
  maskable interrupts natively, so the path stays disarmed and the guest sees
  the interrupt directly with its own IF/TPR/EOI semantics.

  This is safe because a VM exit loads RFLAGS with 0x2 (IF=0) and no root-mode
  code path executes STI: the only POPF/IRET instructions in the root image are
  the #GP/NMI handlers restoring flags the CPU pushed while IF was already 0.
  An interrupt that arrives while root runs therefore stays pending in the
  local APIC's IRR and is delivered on the next VM entry, exactly as if the
  guest had been executing.

  Idempotent; compares the live VMCS fields and skips the VMWRITEs when they
  already match.  Callable from the VM-exit path and from the S3 wake path
  (which VMLAUNCHes directly, without going through the dispatcher tail).

  @param[in] CpuIndex  Logical CPU whose loaded VMCS to update.
  @param[in] Enable    TRUE: arm ext-int exiting + ACK on exit (VM86 phase).
                       FALSE: disarm both (all other modes).

  @retval EFI_SUCCESS       the wanted state is in the VMCS (and cached).
  @retval EFI_UNSUPPORTED   the hardware does not offer the required controls
                            (logged; the caller keeps running with whatever
                            state was achievable).
  @retval EFI_DEVICE_ERROR  VMREAD/VMWRITE failed.
**/
EFI_STATUS
VmxSetVm86InterruptArming (
  IN UINTN    CpuIndex,
  IN BOOLEAN  Enable
  );

/**
  Return the current ROOT-mode RFLAGS (VmxExitAsm.S).

  Diagnostic use only (V32): the external-interrupt-exiting design assumes the
  root CPL0 context always runs with IF=0.  The exit path samples this to prove
  it instead of trusting the SDM argument alone.
**/
UINT64
VmxRootRflags (
  VOID
  );

/**
  FXSAVE64 / FXRSTOR64 (V32/B4).

  Replaces EDK II's AsmFxSave/AsmFxRestore, which are the legacy 32-bit forms
  even on x64 and therefore truncate the guest's x87 FIP/FDP to 32 bits across
  every VM exit.  The buffer must be 16-byte aligned and is the full 512-byte
  legacy area in FXSAVE64 format (which also carries XMM8..XMM15).
**/
VOID
EFIAPI
VmxFxSave64 (
  IN OUT VOID  *Buffer
  );

VOID
EFIAPI
VmxFxRestore64 (
  IN CONST VOID  *Buffer
  );

VOID
VmxTrapIoPort (
  IN UINT16  Port
  );

UINT16
Sse42HvAcpiGetSleepPort (
  VOID
  );

UINT16
Sse42HvAcpiGetSleepPortB (
  VOID
  );

BOOLEAN
Sse42HvAcpiSleepStateTrusted (
  VOID
  );

/**
  v53 (audit F-03): reconstruct the 2-byte PM1_CNT value from ANY access that
  overlaps a PM1a/PM1b control register (byte at the base or at base+1, 16-bit,
  32-bit).  One classifier then sees every architectural I/O form.
**/
BOOLEAN
Sse42HvAcpiNormalizeSleepWrite (
  IN  UINT16  Port,
  IN  UINT8   Size,
  IN  UINT64  Value,
  IN  UINT16  Pm1a,
  IN  UINT16  Pm1b,
  OUT UINT16  *Value16
  );

UINT16
Sse42HvAcpiResolveSleepPort (
  IN UINT16  ContextPort
  );

//
// v42 (audit I): classification of an OUT to the trapped PM1a_CNT port.  The
// VM-exit path must never forward an SLP_EN write whose SLP_TYP matches neither
// the learned \_S3 nor the learned \_S5 value while S3 is armed: the chipset
// would suspend with the hypervisor armed and the OS would wake on bare metal.
//
// v46: an UNARMED platform that nevertheless advertised \_S3 (S3Found) must not
// pass such a write through either.  The rename removes every \_S3 definition
// it can see, but a Method(\_S3) computes its SLP_TYP at runtime (so it can
// never be learned statically), and a definition in a table the scan could not
// patch survives.  On such a platform an unknown SLP_EN write is a real suspend
// request racing an unarmed hypervisor: REFUSE it.  Pass-through remains only
// when no \_S3 exists at all.
//
// v53 (audit F-02): Trusted=FALSE means the scan never proved the sleep picture
// (no FADT/DSDT/PM1a port).  Then even "no \_S3 was found" cannot be believed,
// so every SLP_EN write is REFUSED.  S5 (power off -> cold boot) stays the one
// safe forward.
//
#define SSE42HV_SLEEP_NONE    0u   ///< ordinary PM1 write: forward
#define SSE42HV_SLEEP_S3      1u   ///< learned S3 with SLP_EN: S3 path
#define SSE42HV_SLEEP_S5      2u   ///< learned S5 with SLP_EN: power off
#define SSE42HV_SLEEP_REFUSE  3u   ///< unknown SLP_EN with \_S3 present / S3 armed / unknown scan: drop

UINT32
Sse42HvAcpiClassifySleepWrite (
  IN UINT16   Value16,
  IN BOOLEAN  S3Armed,
  IN BOOLEAN  S3Found,
  IN BOOLEAN  S3SlpTypValid,
  IN UINT8    S3SlpTyp,
  IN BOOLEAN  S5SlpTypValid,
  IN UINT8    S5SlpTyp,
  IN BOOLEAN  Trusted
  );

/**
  v42 (audit I): KAT for the SLP_TYP classifier.
**/
BOOLEAN
Sse42HvAcpiSleepClassifySelfTest (
  VOID
  );

/**
  v49 (audit 3.7): boot KAT for the \_S3 scanner's per-pass accounting.
  Exercises the real scanner on a synthetic DSDT: one rename pass must see and
  rename all four definitions, and an immediately following rename pass must
  see none.  Shared with EmulatorKAT.c so the policy pass's
  "found in this pass vs renamed in this pass" comparison cannot silently
  regress to a boot-wide counter.
**/
BOOLEAN
Sse42HvAcpiScanAccountingSelfTest (
  VOID
  );

/**
  Is this pointer the base of a real RSDP?  Only the signature is checked
  here; the caller's own validation (revision, size, checksums) follows.

  Shared with MadtX2Apic.c: an ACPI 1.0 config-table entry that does not start
  with "RSD PTR " is not an RSDP (OVMF publishes the 2.0 entry pointing at
  RSDP+0x14), and consuming it walks into the middle of the table.
**/
BOOLEAN
RsdpSignatureOk (
  IN UINT8  *Rsdp
  );

/**
  Write the learned ACPI sleep state (PM1a_CNT port, \_S3/\_S5 SLP_TYP) into one
  per-CPU context.

  Must be called for every CPU *after* VmxInitializeForCpu has zeroed its
  context: the entry-time ACPI scan runs BEFORE the per-CPU VMX bring-up, so
  without this the context's Pm1aCntPort stays 0 for the whole boot and the
  SLP_EN trap compares the guest's write against the PCD fallback port instead
  of the firmware's real one (measured on Clover/SeaBIOS: the OS's PM1a_CNT
  write to 0xB004 was not recognised and reached the hardware unvirtualised).
**/
VOID
Sse42HvAcpiPublishToContext (
  IN VMX_CPU_CONTEXT  *Ctx
  );

EFI_STATUS
VmxLaunchGuest (
  VOID
  );

EFI_STATUS
VmxLaunchGuestForCpu (
  UINTN  CpuIndex,
  UINTN  GuestRip,
  UINTN  GuestRsp,
  UINTN  GuestRflags
  );

//
// VMCS setup helpers - non-static because S3Resume.c's park-VMCS path
// calls them.  Defined in Vmx.c.
//
EFI_STATUS
VmxSetupVmcsHost (
  VMX_CPU_CONTEXT  *Ctx
  );

EFI_STATUS
VmxSetupVmcsControls (
  VMX_CPU_CONTEXT  *Ctx
  );

//
// v46: is a guest value for CR3 architecturally loadable?
//
// Native MOV CR3 faults with #GP(0) only for reserved bits: in IA-32e mode the
// bits above MAXPHYADDR (CPUID.80000008H:EAX[7:0]); outside IA-32e mode the
// operand is 32 bits and the caller must have truncated it, so every value is
// loadable.  CR3[4:0] are IGNORED in PAE paging (SDM Vol. 3A Table 4-7), not
// reserved, so a misaligned value is NOT a fault and must not invent one.
//
// The VMM previously wrote the guest's value through unmasked: a 64-bit value
// with reserved bits set made the next VM entry fail (reason 33, "invalid guest
// state"), and the repair ladder then injected a #GP at the RIP AFTER the
// instruction - the handler had already advanced it - whereas native silicon
// faults with the instruction unretired.
//
BOOLEAN
VmxCr3ValueIsLegal (
  IN UINT64   Value,
  IN BOOLEAN  LongMode,
  IN UINT32   MaxPhyAddr
  );

//
// v46: the DR6 value a single-step #DB leaves behind (DR6.BS set, every other
// software-visible bit preserved).  Hardware sets DR6.BS when it raises the trap;
// a synthetic #DB injected through VM-entry interruption information does not,
// so the exit path applies this before injecting the event.
//
#define X86_DR6_BS  BIT14

UINT64
VmxDr6AfterSingleStep (
  IN UINT64  Dr6
  );

//
// v46: ReadyToBoot evidence line for the debug-build RIP-progress detector.
// No-op when SSE42HV_DEBUG_CHECKS is 0.
//
VOID
VmxRipProgressSummary (
  VOID
  );

//
// Return the logical-CPU index of the caller (0 = BSP).  Tries CPUID
// leaf 0xB (x2APIC ID / extended topology, Nehalem+) first; on CPUs
// that do NOT enumerate leaf 0xB - which includes Wolfdale and every
// other pre-Nehalem Core 2 - falls back to the 8-bit initial APIC ID
// in CPUID(1) EBX[31:24].  Both lookups hit the same
// mApicIdToCpuIndex[] table, so the fallback is transparent to every
// caller.  Safe in VMX root; does not require a per-CPU GS base.
//
// CRITICAL: the previous implementation returned 0 whenever leaf 0xB
// was missing.  On a Wolfdale (the actual target hardware) every AP
// exit therefore resolved to BSP index 0 and spilled into gGuest[0],
// corrupting the BSP's saved state.  The fallback below fixes that
// for every OS-agnostic guest that brings up APs.
//
UINTN
VmxGetCurrentCpuIndex (
  VOID
  );

//
// The CPUID-only resolver (the exit handler's fallback).  Exported so the
// first exit on each CPU can validate the HOST_RSP fast index against it.
//
UINTN
VmxGetCurrentCpuIndexByCpuid (
  VOID
  );

//
// FAST PATH for the exit handler: derive this CPU's logical index from the
// host stack pointer.
//
// Every VM exit loads HOST_RSP, and the host stacks are allocated as one
// contiguous runtime-arena pool with a fixed slot size, so in VMX root (and
// only there) this CPU's index is ((UINTN)&Local - PoolBase) / SlotSize.
// ``VmxGetCurrentCpuIndex'' and ``VmxGetCurrentGuestState'' try this first and
// fall back to CPUID / RDMSR when the pointer is not in the pool (driver entry,
// pre-launch self-tests, guest-mode callers).
//
// Why: on the Bochs rigs this CPU class does not enumerate CPUID leaf 0xB, so
// the CPUID fallback costs TWO CPUID instructions (measured 1.09 us of host
// time per call), and a PCMPISTRI exit calls the resolver 20+ times.  The
// pointer arithmetic is ~6 instructions with no serialising instruction.
//
// Returns TRUE (and the index) only when the pointer proves VMX-root context.
//
BOOLEAN
VmxCpuIndexFromHostStack (
  OUT UINTN  *CpuIndex
  );

//
// Host stack slot geometry.  VmxExitAsm.S hardcodes the shift (see .set
// HOST_STACK_SHIFT there); keep the two in step.
//
#define VMX_HOST_STACK_SHIFT  15
#define VMX_HOST_STACK_SIZE   (1u << VMX_HOST_STACK_SHIFT)

//
// v48 (audit M-07): a valid VMX-root frame cannot sit in the top 0x100 bytes of
// its own slot: HOST_RSP is loaded as slot_base + VMX_HOST_STACK_SIZE - 0x100
// and only decreases from there.  A frame observed at offset
// [VMX_HOST_STACK_SIZE - 0x100, VMX_HOST_STACK_SIZE) is therefore an overflow
// from the NEXT slot, and the fast index would name the wrong vCPU.  Both the
// C resolver and the trampoline reject that range and fall back to CPUID
// (fail closed onto the always-correct slow path).
//
#define VMX_HOST_STACK_TOP_GUARD  (VMX_HOST_STACK_SIZE - 0x100)

//
// v48 (audit F-11): root-mode busy-wait budgets are expressed in TSC ticks,
// never loop iterations.
//
// v60 (audit N-4): the ticks-per-millisecond figure is MEASURED at boot, not
// assumed.  It used to be a hard-coded 3.2 GHz constant, which was the wrong
// machine for the 2.93 GHz Wolfdale target: every nominal 10 ms phase ran
// 10.9 ms there, and a part faster than 3.2 GHz would have run the same
// teardown deadlines SHORT - the unsafe direction.  The published value is:
//
//   1. calibrated against the ACPI PM timer (FADT PM_TMR_BLK; the ACPI spec
//      fixes that counter at 3.579545 MHz) when a sane FADT + counter exists;
//   2. else CPUID.15H (crystal Hz * EBX/EAX) or CPUID.16H (base MHz);
//   3. else the TOP OF THE BAND as the conservative default: 5 GHz over-waits
//      for every part inside the 0.5-5 GHz acceptance band.  (The old 3.2 GHz
//      default over-waited only for parts slower than 3.2 GHz; a faster part
//      whose calibration failed would have run the same deadlines short.)
//
// AcpiSleep.c owns the calibration and logs the path taken.  It is a runtime
// variable, not a #define, because S3Resume.c reads it after ExitBootServices
// from the relocated image copy: any re-calibration after VmxHostPrepare must
// be mirrored with VmxHostSyncScalar (Sse42HvTscPublish does that).  A
// measured value outside this band is rejected as a broken reference - the
// emulator's virtual TSC advances at its instruction rate (~MHz), not at a
// plausible CPU frequency, so a rig keeps the conservative default.
//
#define SSE42HV_TSC_TICKS_PER_MS_MIN      500000ULL    // 0.5 GHz
#define SSE42HV_TSC_TICKS_PER_MS_MAX      5000000ULL   // 5 GHz
#define SSE42HV_TSC_TICKS_PER_MS_DEFAULT  SSE42HV_TSC_TICKS_PER_MS_MAX
#define SSE42HV_ACPI_PM_TIMER_HZ          3579545ULL   // ACPI spec, fixed

//
// Which reference produced mTscTicksPerMs.  Logged and pinned by the KAT.
//
#define SSE42HV_TSC_SRC_CONSTANT  0u   ///< no usable reference: band-top default
#define SSE42HV_TSC_SRC_CPUID16   1u   ///< CPUID.16H base frequency
#define SSE42HV_TSC_SRC_CPUID15   2u   ///< CPUID.15H crystal * EBX/EAX
#define SSE42HV_TSC_SRC_PM_TIMER  3u   ///< ACPI PM timer measurement

//
// The calibrated ticks-per-millisecond and the source that produced it.  Both
// are mirrored into the relocated image copy (VmxHostSyncScalar) before the
// first VM exit that can consume them.
//
extern UINT64  mTscTicksPerMs;
extern UINT32  mTscCalibSource;

/**
  TRUE when the TSC calibration found a real reference (ACPI PM timer or
  CPUID.15H/16H), i.e. mTscTicksPerMs is a measured wall-clock rate rather
  than the conservative band-top default.  Callers that need a real time base
  (the SVM AP park wait) use the TSC only when this is TRUE; the emulator's
  virtual TSC is rejected by the band and keeps the fixed pause budget.
**/
BOOLEAN
Sse42HvTscIsCalibrated (
  VOID
  );

/**
  Convert milliseconds to TSC ticks using the calibrated value.  Every
  root-mode deadline must go through this, never through a literal rate.
**/
UINT64
Sse42HvTscMsToTicks (
  IN UINT64  Milliseconds
  );

/**
  Publish the calibrated value into the relocated image copy.  Safe to call
  before VmxHostPrepare (no-op); must be called after any re-calibration.
**/
VOID
Sse42HvTscPublish (
  VOID
  );

/**
  Calibrate mTscTicksPerMs from the best available reference and record the
  source.  Idempotent and cheap when the answer does not change; every path
  is logged.  Call at driver entry and again at ReadyToBoot (the ACPI tables
  may only be installed by then).
**/
VOID
Sse42HvTscCalibrate (
  VOID
  );

/**
  Pure conversion + sanity check used by the calibration and pinned by the
  KAT: TscHz = TscTicks * ReferenceHz / ReferenceTicks, accepted only when
  the reference window is at least 1 ms and the result is a plausible TSC
  frequency (SSE42HV_TSC_TICKS_PER_MS_MIN..MAX).  Returns FALSE and leaves
  *TscHz untouched for a zero/too-short/absurd reference.
**/
BOOLEAN
Sse42HvTscCalibFromReference (
  IN  UINT64  ReferenceHz,
  IN  UINT64  ReferenceTicks,
  IN  UINT64  TscTicks,
  OUT UINT64  *TscHz
  );

//
// v48 (audit H-01): byte 0 of gVmxHostBlock.ApTeardownPhys.  The BSP writes it
// when it refuses/fails the guest launch after APs are already in VMX non-root;
// every AP's next VM exit sees it and executes VMXOFF before halting.
//
#define SSE42HV_AP_TEARDOWN_MAGIC  0xA5

//
// Base of the contiguous host-stack pool (0 = pool unavailable: the fast path
// is off and every resolver takes its slow path).  Read directly by
// VmxExitAsm.S, so it must have global linkage.
//
extern UINTN  mVmxHostStackPoolBase;

//
// Number of host-stack slots in that pool.  The trampoline's HOST_RSP fast
// path bounds the derived index by this value: a fixed bound (it used to be
// 0x100) admitted offsets that then indexed gGuest[] - which has only
// SSE42HV_MAX_VCPU entries - so a corrupted/late RSP could read and write
// arbitrary per-CPU state.  Anything outside the pool falls back to CPUID.
//
extern UINTN  mVmxHostStackPoolSlots;

//
// TRUE when this platform has CPUs that EFI_MP_SERVICES does not expose, so the
// driver provisions and self-starts them (Clover/SeaBIOS: MADT 2, MP services
// 1).  The HOST_RSP fast CPU index is disabled on such a platform - the
// self-started AP's root context does not correspond to a host-stack-pool slot,
// and enabling it there broke that AP's VM entry (measured on the Clover 2-CPU
// rig before the gate existed).  Set from the driver entry once the platform's
// CPU counts are known, before VmxHostPrepare/VmxInitialize.
//
extern BOOLEAN  mVmxPlatformHasSelfStartAps;

//
// One-line exit accounting at a phase boundary (audit gap R4).  DEBUG_ERROR,
// called once at ReadyToBoot and once at ExitBootServices - never per exit.
//
VOID
VmxExitSummary (
  IN CONST CHAR8  *Why
  );

//
// The guest-visible CR4, i.e. what a `mov r, cr4` in the guest returns: the
// CR4 read shadow with the host-owned VMXE bit removed.  CPUID.01H:ECX[27]
// (OSXSAVE) must be derived from this, not from a constant and not from
// VMCS_GUEST_CR4 (whose OSXSAVE bit is host-owned and therefore always 0 on
// this XSAVE-less host).  Returns 0 when no VMCS is current (root-mode
// self-test), which is also the architectural reset value.
//
UINT64
VmxGetGuestCr4View (
  VOID
  );

//
// v56 (audit "CR4/VMXE"): the single builder for every launch path's
// VMCS_CR4_READ_SHADOW.  CR4.VMXE is hypervisor state - CR4_FIXED0 forces it
// into the real field (VMXON requires it), but the guest must never see that
// VMX is enabled.  OSXSAVE is the opposite case: the guest may request it, the
// real field cannot carry it on this XSAVE-less host, so the read shadow is the
// only place it can live.  All four launch sites (boot, park, SIPI/VM86, S3
// wake) use this function; the boot KAT pins that it can never leave VMXE set.
//
UINT64
EFIAPI
VmxGuestCr4Shadow (
  IN UINT64  Cr4Real,
  IN UINT64  Cr4Requested
  );

//
// Build the APIC-ID -> CPU-index table used by VmxGetCurrentCpuIndex.
// Call once at driver entry, after EFI_MP_SERVICES has been located.
// Returns the number of logical processors found.  Safe to call with
// MpServices == NULL (returns 1, treating the system as BSP-only).
//
UINTN
VmxInitApicIdMap (
  EFI_MP_SERVICES_PROTOCOL  *MpServices
  );

//
// TRUE if the APIC ID belongs to a CPU the firmware exposed through
// EFI_MP_SERVICES, i.e. one this driver can virtualize.  Used by the MADT
// rewrite to advertise only those processors to the guest.
//
BOOLEAN
VmxIsApicIdPresent (
  IN UINT32  ApicId
  );

//
// The APIC-ID -> dense CPU-index table itself (Vmx.c).  0xFF = absent.
// DxeMain publishes a self-started CPU into it before VmxHostPrepare, and
// clears the entry again if the CPU could not be started.
//
extern UINT8  mApicIdToCpuIndex[256];

//
// Value of an mApicIdToCpuIndex[] entry that names no virtualized CPU.  Shared
// with DxeMain.c, which clears the entry of a CPU that failed bring-up (H-03).
//
#define SSE42HV_APIC_ID_INVALID  0xFFu

//
// Per-CPU state accessed from the VM-exit trampoline (VmxExitAsm.S).
// These are arrays indexed by the current CPU number so that each
// CPU's exits land in its own slot and do not race with another CPU
// handling its own exit concurrently.
//
//   gGuest[]           - saved GPR / XMM / RIP state per CPU
//   gInsnBytes[][]     - diagnostic/self-test instruction scratch
//
// (The gLaunchRip / gLaunchRsp / gLaunchRflags globals that used to be
// here are gone - the captured launch state now flows from
// AsmVmxLaunchTrampoline to VmxLaunchGuestForCpu as register args.)
//
// The trampoline resolves the current CPU index via CPUID 0xB and
// indexes these arrays.  See VmxExitAsm.S.
//

//
// Wrappers around VMREAD / VMWRITE that translate VMX instruction errors
// to EFI_STATUS.  Used everywhere else in the driver.
//
EFI_STATUS
EFIAPI
VmxWrite (
  UINT32  Field,
  UINTN   Value
  );

EFI_STATUS
EFIAPI
VmxRead (
  UINT32  Field,
  UINTN   *Value
  );

// -------------------------------------------------------------------
// VmxHost.c - host-block relocation subsystem.
//
// The whole VM-exit path runs from a relocated image copy in
// EfiReservedMemory so that after the OS loader calls ExitBootServices
// Windows (or any other OS) cannot reclaim the host stack, the VMCS
// arena, or the C dispatcher's code.  Without this, the first VM-exit
// that fires after ExitBootServices jumps into freed boot-services
// memory and triple-faults.
//
//   VmxHostRelocateSelfEarly - FIRST action of the entry point: copy the
//                     driver image into EfiReservedMemoryType below 4 GiB
//                     and apply the PE/COFF base relocations, before any
//                     other state is initialized.  The driver then executes
//                     from the copy; both back-ends share it and the original
//                     image is never referenced again.
//   VmxHostPrepare  - allocate the host block (arena, GDT/TSS/private IDT,
//                     identity page tables) inside the copy.  The image copy
//                     is already made by VmxHostRelocateSelfEarly; there is
//                     no second copy, and a caller without the early copy is
//                     refused.
//   VmxHostSyncState - publish the per-CPU gVmxContext snapshot into the
//                     relocated copy.  With the single-image design the caller
//                     already runs in the copy, so it is an identity operation
//                     kept for the pre-copy call sites.
//   VmxHostNotifyExitBootServices - record the transition so no future
//                     teardown path touches gBS after the OS owns the
//                     machine.  No-op today except for the snapshot.
//   VmxHostTeardown  - release the runtime arena.  The relocated image is NOT
//                     freed: the caller and every launched AP execute from it.
// -------------------------------------------------------------------
EFI_STATUS
VmxHostRelocateSelfEarly (
  IN EFI_HANDLE  ImageHandle
  );

EFI_STATUS
VmxHostPrepare (
  IN EFI_HANDLE  ImageHandle,
  IN UINTN        NumCpus
  );

VOID
VmxHostSyncState (
  VOID
  );

VOID
VmxHostSyncCpuState (
  IN UINTN  CpuIndex
  );

//
// Copy one original-image variable (scalar or small struct) into the
// relocated image's instance.  Needed for state that is decided after
// VmxHostPrepare() but read by the VM-exit path (e.g. the x2APIC platform
// lock taken at the ReadyToBoot/ExitBootServices OS handoff).
//
VOID
VmxHostSyncScalar (
  IN VOID   *Variable,
  IN UINTN  Size
  );

//
// v46: debug-build two-image drift check (SSE42HV_DEBUG_CHECKS).  Compares the
// fields of the original gVmxContext[] slots with the relocated copy at
// ReadyToBoot, after every publish point has run.  Returns the number of fields
// that differ (0 = in sync); the caller logs the result so a forgotten publish
// becomes a startup line instead of a stale read in the exit path.
//
UINTN
VmxHostCheckCopySync (
  VOID
  );

//
// v48 (audit F-10): compile-time/runtime arena-budget accounting check.  Pure
// arithmetic over the constants in VmxHost.c; the boot KAT calls it so an
// under-sized arena is a named startup failure instead of a mysterious
// "park VMCS arena exhausted" later in S3 arming (the v46 live-lock class).
//
BOOLEAN
VmxHostArenaBudgetSelfTest (
  VOID
  );

//
// v48 (audit F-01): one-shot root-NMI injection bookkeeping test.  Exercises
// the consume-at-next-exit rule without touching a VMCS (see VmxExit.c).
//
BOOLEAN
VmxNmiOneShotSelfTest (
  VOID
  );

//
// v48 (audit F-03): the predicate shared by the single-shot and REP string-I/O
// paths.  TRUE means the access must be forwarded to real hardware (a firmware
// BSP thunk or the S3 wake guest); FALSE means it is an AP SIPI stub and the
// access is discarded.
//
BOOLEAN
Vm86StringIoForwards (
  IN BOOLEAN  GuestVm86Mode,
  IN BOOLEAN  WakeGuestMode
  );

///
/// M-3: TRUE once the ExitBootServices notification has fired.  The original
/// image's copy is set there and mirrored into the relocated copy by
/// VmxHostSyncScalar, so code running from the exit path (EmulatorCrypto.c's
/// DRBG seed fallback) can fail closed instead of calling through a
/// boot-services table the OS has already retired/zeroed.
///
extern BOOLEAN  mExitBootServicesSeen;

//
// CLOVER boot-services table repair (DxeMain.c / VmxExit.c).
//
// The firmware zeroes the EFI_BOOT_SERVICES table at ExitBootServices
// (DxeCore's CoreExitBootServices) yet its own runtime drivers still call
// gBS->RaiseTPL/RestoreTPL, because the ExitBootServices notification that
// would set their EfiAtRuntime flag is never delivered.  The table is kept
// mapped by the runtime map compatibility layer; these globals carry a copy
// of it into the relocated image so the VM-exit path can put it back once
// the firmware has zeroed it.
//
extern EFI_BOOT_SERVICES  gCompatSavedBs;
extern UINT64             gCompatBsPhys;
extern UINT32             gCompatBsState;

VOID
VmxCompatRepairBootServices (
  VOID
  );

//
// V31 (C-3): per-CPU "the last pass-through WRMSR raised #GP" flag.  The VMX
// root #GP handler (VmxExitAsm.S) sets this CPU's byte when the bare WRMSR in
// VmxMsrPassThroughWrite faults; HandleMsrWrite consumes it and delivers a
// guest #GP(0) with RIP unadvanced instead of reporting a success that never
// happened.  Referenced by name from VmxExitAsm.S, so it must stay a plain
// array with external linkage.
//
extern UINT8  mMsrWriteGpFault[SSE42HV_MAX_VCPU];

VOID
VmxHostNotifyExitBootServices (
  VOID
  );

//
// Cold-boot AP self-start (S3Resume.c).  Used when EFI_MP_SERVICES exposes
// fewer CPUs than the firmware's MADT enumerates (Clover/SeaBIOS: one on a
// two-vCPU machine).  Starts the missing AP with INIT-SIPI-SIPI into a
// long-mode stub that calls the normal ApVmxEntry, so the AP is virtualized
// and recorded exactly like a firmware-started one.
//
typedef struct {
  volatile UINT32  Flag;      ///< 0 = running, 1 = VMX non-root reached, 2 = failed
  UINT32           CpuIndex;
} AP_SELF_START_CONTEXT;

EFI_STATUS
Sse42HvApSelfStart (
  IN UINTN   CpuIndex,
  IN UINT32  ApicId,
  IN UINTN   EntryPoint
  );

VOID
VmxHostTeardown (
  VOID
  );

//
// Map an address in the original driver image to its corresponding
// address in the relocated copy.  Returns the input unchanged before
// VmxHostPrepare() has run or if the input is outside the image range.
// Used by VmxSetupVmcsHost() to write the relocated VmxAsmHostEntry
// address into VMCS HOST_RIP so VM-exits after ExitBootServices land
// in the surviving copy.
//
UINTN
VmxHostGetRelocatedSymbol (
  IN UINTN  OriginalAddr
  );

//
// Pointer-typed convenience wrapper around VmxHostGetRelocatedSymbol.
// Existing call sites in S3Resume.c pass (VOID *) function pointers
// (e.g. S3VmxReArm) through this.
//
VOID *
VmxHostCopyOf (
  IN VOID  *OriginalAddr
  );

//
// Runtime-typed (EfiRuntimeServicesData) aligned-page allocator backed
// by the per-CPU host arena.  Used by Vmx.c's allocation helpers so the
// VMXON region / VMCS / bitmaps / host stack survive ExitBootServices.
// Returns NULL on exhaustion (callers treat as fatal, same as
// AllocateAlignedPages).
//
EFI_STATUS EFIAPI VmxHostReadGuestPhysical (IN VOID *Context, IN UINT64 PhysicalAddress, OUT VOID *Buffer, IN UINTN Length);
EFI_STATUS EFIAPI VmxHostWriteGuestPhysical (IN VOID *Context, IN UINT64 PhysicalAddress, IN CONST VOID *Buffer, IN UINTN Length);
EFI_STATUS EFIAPI VmxHostAtomicOrGuestPhysical64 (IN VOID *Context, IN UINT64 PhysicalAddress, IN UINT64 Expected, IN UINT64 Bits, OUT UINT64 *Observed, OUT BOOLEAN *Applied);

VOID *
VmxHostAllocAlignedRuntimePages (
  IN UINTN  Pages
  );

//
// Short alias for VmxHostAllocAlignedRuntimePages used by S3Resume.c.
//
VOID *
VmxHostAllocPages (
  IN UINTN  Pages
  );

//
// H-2 (v52 audit): per-vCPU TSS slots.  Guest=FALSE is the host TR slot,
// Guest=TRUE is the VM86 guest TR slot (the one whose +0x48..+0x67 bytes are
// the VME interrupt-redirection bitmap).  The two are separate per CPU, and
// separate CPUs never share a slot.
//
VOID *
VmxHostTssForCpu (
  IN UINTN    Cpu,
  IN BOOLEAN  Guest
  );

//
// C-1 (v52 audit): is [Base, Base+Length) inside a driver-owned range (the
// relocated image or the VMX arena)?  Backs VMX_HOST_OWNED_ASSERT.
//
BOOLEAN
VmxHostRangeIsHostOwned (
  IN UINT64  Base,
  IN UINT64  Length
  );

//
// Translate a virtual address to its physical address by walking the current
// page tables.  VMXON/VMCS references are physical; the firmware's mapping must
// not be assumed to be 1:1 (see the comment on the implementation).
//
VOID
S3TestTriggerS3 (
  VOID
  );

/**
  ReadyToBoot hook of the S3 wake chain (legacy firmware with no PI S3 stack).

  Caches the FACS physical address / length / version (the SLP_EN trap runs
  after ExitBootServices and cannot walk gST) and disarms the chain - and with
  it S3 itself - when the FACS cannot be found or has no 32-bit waking vector
  field.  A no-op unless S3ResumeInit armed the wake-chain mode.
**/
VOID
S3WakeChainPrepare (
  VOID
  );

/**
  v53 (audit F-08): TRUE when Phys is a legal legacy-PAE CR3 for the S3 wake
  guest (32-byte aligned, five pages entirely below 4 GiB).  Pure; pinned by the
  boot KAT.
**/
BOOLEAN
S3WakePdptUsable (
  IN UINT64  Phys
  );

/**
  Diagnostic (the sub-1-MiB OOM hunt): walk the live UEFI memory map with
  GetMemoryMap() and print every descriptor that lies below 1 MiB - type,
  start, page count - plus a free-conventional-page count for that window.
  Emits at DEBUG_ERROR so it survives the shipped PcdDebugPrintErrorLevel
  (0x80080000 = ERROR|EVENT); the sub-1-MiB window is the only place the
  S3 wake page can live, so its exhaustion is a first-order fact, not noise.
  @param[in]  Tag  short label identifying the call site (<= 24 chars).
  @retval     EFI_SUCCESS  the map was read and printed; EFI_NOT_FOUND when
            the map buffer could not be allocated (the dump is skipped).
**/
EFI_STATUS
Sse42HvDumpSub1MMap (
  IN CONST CHAR8  *Tag
  );

/**
  v53 (audit F-13) / v56 (audit H-1): the architectural validity check of
  XGETBV.  XGETBV has NO CPL requirement - the SDM's #GP list is only "invalid
  XCR in ECX" - so this validates the selector alone (ECX = 0 is the only XCR
  this driver implements).  Split out so the boot KAT can enumerate it without
  executing the instruction.  EFI_DEVICE_ERROR means the guest would have
  taken #GP.
**/
EFI_STATUS
XsaveXgetbvAllowed (
  IN UINT32  Selector
  );

UINT64
VmxHostVaToPa (
  IN VOID  *Va
  );

// -------------------------------------------------------------------
// Host-block descriptor.  VmxHost.c populates this; S3Resume.c's
// VmxSetupVmcsParkGuest reads it to find the identity PML4, the
// private GDT, and the TSS that survive S3 (everything lives in
// EfiRuntimeServicesData).
// -------------------------------------------------------------------
typedef struct {
  UINT64    Pml4Phys;          ///< Identity-mapped 4-level page tables (CR3 value)
  UINT64    Pdpt32Phys;        ///< 4-entry PAE PDPT (Present only) for non-IA-32e guests
  ///
  /// v48 (audit H-03): the legacy-PAE PDPT above is now allocated from the
  /// runtime arena, so the N9 U/S=0 hardening covers it.  This page is the
  /// shared AP-teardown mailbox used by the refusal/failure paths: byte 0 is
  /// the request magic, bytes 1..64 are the per-CPU "VMX is off" acks.  It is
  /// arena-backed so every image copy and every CPU sees the same memory
  /// (the relocated image's gVmxHostBlock is a *copy* of this struct).
  ///
  UINT64    ApTeardownPhys;
  VOID     *GuestGdt;          ///< Private GDT (>= 0x100 bytes)
  UINT16    GuestGdtLimit;
  VOID     *Tss;               ///< 64-bit TSS (>= 0x68 bytes)
  UINT16    GuestTrSelector;   ///< Selector of the TSS entry in GuestGdt
  VOID     *Idt;               ///< Private 256-entry IDT (VMX root and S3)
  UINT16    IdtLimit;
  ///
  /// IA32_VMX_MISC (MSR 0x485) bit 8, cached at VmxHostPrepare time.
  /// Per SDM Vol. 3D -A.6, bit 8 = 1 advertises support for the
  /// WAIT_FOR_SIPI guest activity state (value 3).  This is a
  /// CAPABILITY, not a per-part fact: an earlier version of this
  /// comment asserted "Penryn / Wolfdale (Core 2 E8x00) has bit 8 = 0",
  /// but the audit's reading of a real Wolfdale IA32_VMX_MISC =
  /// 0x403C0 has bits 6/7/8 SET - i.e. WAIT_FOR_SIPI IS supported on
  /// that part.  See docs/S3_REAL_HARDWARE_UNVALIDATED.md.  Never
  /// encode a per-part answer here; always read the bit.
  /// HandleInit branches on this cached bit: if set, it writes
  /// WAIT_FOR_SIPI as before; if clear, it writes HLT (bit 6 of the
  /// same MSR) and gates the SIPI wake off the software WaitForSipi
  /// flag instead.  Reading the MSR once here (rather than per-exit)
  /// avoids the cost on the INIT/SIPI hot path.
  ///
  BOOLEAN   VmxMiscWaitForSipiSupported;
  ///
  /// The RAW hardware value of the same bit, cached beside the field above.
  ///
  /// VmxMiscWaitForSipiSupported follows the REAL hardware bit now (the old
  /// rig override that forced it FALSE is gone, because it hid the real path
  /// from every test).  The two fields therefore agree; they are kept
  /// separate because the cold-boot self-start park (Vmx.c, S3Resume.c) is
  /// defined in terms of what the HARDWARE supports, not the INIT policy.
  ///
  BOOLEAN   VmxMiscWaitForSipiHw;
} VMX_HOST_BLOCK;

extern VMX_HOST_BLOCK  gVmxHostBlock;

//
// Segment-access-rights encoding for an "unusable" segment.  SDM
// -24.4.1 "segment unusable": bit 16 = 0 marks the segment unusable,
// which tells VM-entry to skip the consistency checks on its other
// fields.  Used for FS / GS / LDTR when the hypervisor does not
// require them.
//
#define VMX_SEG_UNUSABLE  0x10000u

//
// S3 wake chain: CR0 the OS wake guest is told it has while it runs in VM86 /
// real mode.  Architectural reset value (ET|CD|NW, PE=0, PG=0) - what the OS's
// wake code reads back with `mov %cr0,%eax`, and therefore what makes its PE=1
// write look like a real-mode -> protected-mode transition.  Shared between
// S3Resume.c (the initial guest state) and VmxExit.c (the VM86 re-entry).
//
#define SSE42HV_S3_WAKE_REAL_CR0  0x60000010ull

//
// VMX_WRITE_OR_FAIL: write a VMCS field and bugcheck on failure.  The
// park-guest setup path in S3Resume.c uses this because every write
// there is required for VM-entry consistency - a fail is fatal.
//
#define VMX_WRITE_OR_FAIL(Field, Value)                                    \
  do {                                                                     \
    if (EFI_ERROR (VmxWrite ((Field), (UINTN)(Value)))) {                   \
      DEBUG ((DEBUG_ERROR,                                                  \
              "[Sse42Hv] VMWRITE fail field=0x%x at %a:%d\n",               \
              (UINT32)(Field), __FILE__, __LINE__));                        \
      CpuDeadLoop ();                                                       \
    }                                                                       \
  } while (0)

#endif // __SSE42HV_INTERNAL_H__
