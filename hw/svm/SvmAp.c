/** @file
  Phase A of the OS-facing AP path: pre-stage every AP into SVM and park it in
  its own VMCB before the OS gets control.

  THE PROPERTY
  ============
  The BSP is virtualized at ExitBootServices and reports SSE4.2/POPCNT as
  emulated.  An AP that runs native would execute those instructions for real,
  and an OS thread scheduled there would see different behaviour.  Therefore no
  CPU the OS can run may be outside SVM.  This file gives every AP its own
  VMCB and parks it in guest HLT with the INIT intercept armed; the guest's
  visible CPU set stays one (the pin in SvmHost.c), so the OS cannot start the
  APs, and an INIT that arrives anyway becomes #VMEXIT(INIT) instead of a
  native reset.

  WHY THE PARK HAPPENS AT ExitBootServices AND NOT EARLIER
  =======================================================
  The firmware's own EBS handshake (CpuDxe's MpInitChangeApLoopCallback) sends
  the APs an INIT-SIPI and waits for them.  That handshake runs *inside the
  launch guest*, i.e. after the BSP's VMRUN.  An AP parked before it would
  swallow the firmware's INIT and the firmware would wait forever (the exact
  failure docs/SVM_DESIGN.md section 15.12.5 records).  So the APs are
  pre-staged at driver init - SVM is enabled and the VMCB/HSAVE are built and
  verified on every AP - and then actually parked from the driver's own
  gBS->ExitBootServices wrapper, immediately after the ORIGINAL
  ExitBootServices returns.  That point is after the firmware's own EBS
  notification has completed its AP handshake (the notification queue is LIFO,
  so an EBS event cannot be ordered after CpuDxe's), and still before the OS
  loader regains control.

  THE PARK MECHANISM, AND WHY THERE IS NO APIC TRAP
  =================================================
  The BSP sends each AP its own INIT-SIPI-SIPI to a stub the driver owns (a
  reserved page below 1 MiB, so its vector is ours, not the OS's and not the
  firmware's).  The stub runs in real mode, enters 32-bit protected mode
  (VMRUN requires protected mode), programs EFER.SVME and VM_HSAVE_PA, and
  VMRUNs the AP's VMCB.  The VMCB's guest is real mode at CR0=0x10 with a
  `vmmcall; hlt` at CS.base = the AP's code page:

    * first entry has VMMCALL intercepted.  #VMEXIT(VMMCALL) is the "this AP
      really entered guest mode" handshake; the host clears the VMMCALL
      intercept and resumes at the HLT,
    * second entry has the HLT intercept CLEAR and the INIT intercept ARMED.
      The AP halts inside its VMCB.

  The INIT disposition is the dangerous part.  #VMEXIT sets GIF=0 and leaves
  the INIT pending; taking it would clear EFER and reset the core (APM Vol. 2
  Table 14-1 and section 15.13.4).  The stub therefore never executes STGI and
  never calls SvmDisable(); after #VMEXIT(INIT) it reads EFER (reloaded from the
  HSAVE page with SVME still 1), records it, and halts.  The AP stays ours with
  the INIT pending forever.  A later SIPI is dropped because the AP is not in
  the architectural INIT state (it is halted inside a VMCB), which the canary
  page in this file proves.

  No APIC page is trapped and no ICR write is intercepted: the SIPI vector the
  BSP uses is the driver's own stub, so the driver knows it without seeing the
  OS's ICR.  The OS's INIT-SIPI pair to a parked AP becomes #VMEXIT(INIT) plus
  a dropped SIPI.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CpuLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/SynchronizationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/MpService.h>

#include "Svm.h"
#include "SvmApParkBlob.h"
#include "SvmS3.h"
#include "Apic.h"
//
// The AP's started guest runs through AsmSvmRunLoop(), whose dispatcher spills
// into this CPU's gGuest[] slot - the same GPR/XMM file the BSP uses.
//
#include "Emulator.h"


//
// Phase B (this round): the parked AP is left halted *inside* its VMCB with the
// INIT intercept armed, instead of being probed with a synthetic INIT and then
// halted in host mode.  The OS's own INIT is therefore the #VMEXIT(INIT) that
// publishes InitSeen and parks the stub in its bounded wait for VV.  The
// synthetic-INIT/canary proof of Phase A is evidence for the old end state and
// must not run here: it would consume the pending INIT and put the AP in host
// mode, where a later INIT produces no exit at all.
//
#define SVM_AP_ICR_CAPTURE  1

//
// The per-AP status record the low-memory stub writes and the BSP polls.  The
// offsets are pinned: the stub has no C compiler to generate them from this
// declaration.
//
#define SVM_AP_TRACE_MAX  16   // exits recorded per AP (see ApTrace)

typedef struct {
  UINT32  Entered;              ///< 0x00 first VMRUN returned (VMMCALL exit)
  UINT32  Parked;               ///< 0x04 second VMRUN is about to run
  UINT32  ExitCode;             ///< 0x08 VMCB ExitCode at the last exit
  UINT32  InitSeen;             ///< 0x0C #VMEXIT(INIT) was taken
  UINT32  EferSvme;             ///< 0x10 EFER.SVME read after that exit
  UINT32  VmrunCount;           ///< 0x14 1 after the first entry
  UINT32  ApicId;               ///< 0x18 the CPU's initial APIC ID
  UINT32  Reserved;             ///< 0x1C
  EFI_STATUS  StageStatus;      ///< 0x20 stage-step result (host side only)
  UINT32  Staged;               ///< 0x28 stage-step reached SVM
  UINT32  Vv;                   ///< 0x2C the SIPI vector captured from the ICR
  UINT32  VvValid;              ///< 0x30 VV is published; the stub may start
  UINT32  Starting;             ///< 0x34 1 = start VMRUN about to run, 2 = it returned
  UINT32  StartExitCode;        ///< 0x38 exit code of the started guest
  UINT32  StartRax;             ///< 0x3C guest RAX at that exit
  UINT32  StartRip;             ///< 0x40 guest RIP at that exit
  UINT32  StartCsBase;          ///< 0x44 CS.base = VV << 12
  UINT32  StartTimeout;         ///< 0x48 the stub saw no VV within its bound
  UINT32  Reserved2;            ///< 0x4C
  UINT32  BspApicId;            ///< 0x50 sender's APIC ID (filled by the BSP)
  UINT32  DoorbellSeq;          ///< 0x54 set by the AP BEFORE it rings
  UINT32  DoorbellAck;          ///< 0x58 the sender's host consumed that ring
  UINT32  DoorbellTakes;        ///< 0x5C host NMIs consumed on that exit
  UINT32  NmiExits;             ///< 0x60 #VMEXIT(0x61) seen by the sender
  UINT32  RealForwarded;        ///< 0x64 real NMIs injected into the guest
  UINT32  GuestNmiCount;        ///< 0x68 guest NMI handler count (rig only)
  UINT32  DoorbellEnable;       ///< 0x6C the caller's host NMI gate is up
  UINT32  ApStarts;             ///< 0x70 start VMRUNs this AP has entered
  UINT32  ApTraceCount;         ///< 0x74 exits recorded in ApTrace
  UINT32  ApReserved0;          ///< 0x78 the IVT[30] slot the #SX reads
  UINT32  ApReserved1;          ///< 0x7C
  UINT32  ApTrace[SVM_AP_TRACE_MAX][4]; ///< 0x80 {code, guest RIP, Cr0, Cr4}
} SVM_AP_PARK_STATUS;

STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, Entered) == 0x00, "Entered offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, Parked) == 0x04, "Parked offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, ExitCode) == 0x08, "ExitCode offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, InitSeen) == 0x0C, "InitSeen offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, EferSvme) == 0x10, "EferSvme offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, VmrunCount) == 0x14, "VmrunCount offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, ApicId) == 0x18, "ApicId offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, Vv) == 0x2C, "Vv offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, VvValid) == 0x30, "VvValid offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, Starting) == 0x34, "Starting offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, StartExitCode) == 0x38, "StartExitCode offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, StartRax) == 0x3C, "StartRax offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, StartRip) == 0x40, "StartRip offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, StartCsBase) == 0x44, "StartCsBase offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, StartTimeout) == 0x48, "StartTimeout offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, BspApicId) == 0x50, "BspApicId offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, DoorbellSeq) == 0x54, "DoorbellSeq offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, DoorbellAck) == 0x58, "DoorbellAck offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, DoorbellTakes) == 0x5C, "DoorbellTakes offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, NmiExits) == 0x60, "NmiExits offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, RealForwarded) == 0x64, "RealForwarded offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, GuestNmiCount) == 0x68, "GuestNmiCount offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, DoorbellEnable) == 0x6C, "DoorbellEnable offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, ApStarts) == 0x70, "ApStarts offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, ApTraceCount) == 0x74, "ApTraceCount offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, ApTrace) == 0x80, "ApTrace offset");

//
// One parameter-table entry in the low page.  The stub matches on the APIC ID
// because a SIPI starts the AP with all GPRs reset.  The second half is the
// 64-bit handoff: the mode switch in the stub needs the identity map and the
// host stack, and the C loop needs to know which entry it was called with.
//
// The stub is assembled source that no C compiler sees, so every offset is
// written out in SvmApPark.nasm and pinned here.
//
#define SVM_AP_PARK_ENTRY_OFF_IDENTITY   16
#define SVM_AP_PARK_ENTRY_OFF_STACK_TOP  20
#define SVM_AP_PARK_ENTRY_OFF_RUN_ENTRY  24
#define SVM_AP_PARK_ENTRY_OFF_ENTRY_PA   28

typedef struct {
  UINT32  ApicId;        ///< 0  the APIC ID a SIPI addressed
  UINT32  VmcbPa;        ///< 4  the AP's VMCB
  UINT32  HsavePa;       ///< 8  the AP's VM_HSAVE page
  UINT32  StatusPa;      ///< 12 the AP's SVM_AP_PARK_STATUS page
  UINT32  IdentityCr3;   ///< 16 the VMM identity PML4 (host CR3 for the loop)
  UINT32  HostStackTop;  ///< 20 the per-CPU host stack top (16-byte aligned)
  UINT32  RunEntry;      ///< 24 SvmApGuestEntry() in the relocated copy
  UINT32  EntryPa;       ///< 28 this entry's own physical address
} SVM_AP_PARK_ENTRY;

STATIC_ASSERT (sizeof (SVM_AP_PARK_ENTRY) == 32, "entry size");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_ENTRY, IdentityCr3) ==
               SVM_AP_PARK_ENTRY_OFF_IDENTITY, "IdentityCr3 offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_ENTRY, HostStackTop) ==
               SVM_AP_PARK_ENTRY_OFF_STACK_TOP, "HostStackTop offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_ENTRY, RunEntry) ==
               SVM_AP_PARK_ENTRY_OFF_RUN_ENTRY, "RunEntry offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_ENTRY, EntryPa) ==
               SVM_AP_PARK_ENTRY_OFF_ENTRY_PA, "EntryPa offset");


#define SVM_AP_TABLE_MAX  16

//
// The stub's 32-bit stack lives at the top of its page.
//
#define SVM_AP_STUB_STACK_TOP  0x800

//
// Low-memory placement for the park stub and its canary.  Never a hard-coded
// address: the pages are derived from the firmware's own reservations.
//
// The SIPI vector is the page number (`vector = page >> 12`), so the first page
// must be addressable in real mode and therefore stays below 0xA0000, where the
// VGA/ROM hole begins.  The usable window is then narrowed by what the firmware
// itself owns:
//
//   * BDA 0x40E names the EBDA base when the firmware keeps an EBDA.  The EBDA
//     runs from that base to 0xA0000, so the ceiling is the base rounded DOWN
//     to a page - a page that merely contains the base already overlaps it.
//   * BDA 0x413 (base memory in KiB) can only lower that ceiling further.
//   * the first 64 KiB are the IVT/BDA and real-mode scratch: never used.
//   * the shipped loader's low-memory image and its boot page table at
//     0x93000..0x99000 occupy [0x73000,0x99000): never used.
//   * among the pages the UEFI memory map still reports as
//     EfiConventionalMemory below that ceiling, the HIGHEST pair of consecutive
//     pages is reserved, so the stub sits as far as the map allows from the
//     firmware's own low allocations.
//
#define SVM_AP_LOW_LIMIT      0x000A0000ULL   // 0xA0000: VGA/ROM begins
#define SVM_AP_LOW_FIRST      0x00010000ULL   // leave the IVT/BDA/real-mode area
#define SVM_AP_EBDA_MIN       0x00080000ULL   // a lower BDA 0x40E is not an EBDA
#define SVM_AP_LOADER_PT_LO   0x00073000ULL   // shipped loader image / page table
#define SVM_AP_LOADER_PT_HI   0x00099000ULL
#define SVM_AP_LOW_PAGES      (UINTN)(SVM_AP_LOW_LIMIT / EFI_PAGE_SIZE)
#define SVM_AP_FIRST_PAGE     (SVM_AP_LOW_FIRST / EFI_PAGE_SIZE)

extern UINT64
Sse42HvTscMsToTicks (
  IN UINT64  Milliseconds
  );

//
// TRUE when AcpiSleep.c measured the TSC against a real reference (ACPI PM
// timer or CPUID.15H/16H); FALSE on the Bochs rig, whose virtual TSC is
// rejected by the plausibility band.  The AP waits below use the TSC only when
// it is TRUE.
//
BOOLEAN
Sse42HvTscIsCalibrated (
  VOID
  );

extern UINTN
VmxInitApicIdMap (
  IN EFI_MP_SERVICES_PROTOCOL  *MpServices
  );

extern UINTN
VmxGetCurrentCpuIndex (
  VOID
  );

VOID
SvmApParkAfterEbs (
  VOID
  );

STATIC UINTN       mSvmApMachineCpus;      // MP services logical CPU count
STATIC UINTN       mSvmApStagedMask;       // bit per CPU index, staged at init
STATIC UINTN       mSvmApParkedMask;       // bit per CPU index, parked at EBS
STATIC BOOLEAN     mSvmApPrepared;
STATIC BOOLEAN     mSvmApAllParked;
STATIC UINT32      mSvmApApicId[SVM_MAX_VCPU];
STATIC UINTN       mSvmApTableCount;
STATIC EFI_PHYSICAL_ADDRESS  mSvmApStubPa;
STATIC EFI_PHYSICAL_ADDRESS  mSvmApCanaryPa;
STATIC UINT8      *mSvmApStub;
STATIC UINT8      *mSvmApCanary;
//
// The AP status pages, indexed by logical CPU.  The exit path runs from the
// relocated image copy, which has its own copy of these statics: the park
// syncs them (SvmHostSyncScalar) after the APs are parked and before the
// launcher's first guest-mode exit that can arm the ICR capture.  The pages
// themselves are physical memory, so both copies read the same records.
//
STATIC EFI_PHYSICAL_ADDRESS  mSvmApStatusPa[SVM_MAX_VCPU];

//
// ICR capture bounds.  Both are deliberately small: the sample must be within
// a few PAUSE/RDTSC exits of the STARTUP write, and a miss is a named refusal
// (the AP stays parked, the one-CPU pin stands), never a half-started AP.
//
#define SVM_AP_ICR_MAX_POLLS      64u
//
// ~2 s at 2 GHz; in the Bochs rig the TSC advances one tick per nanosecond of
// emulated time (ips=1e9), so the same number bounds emulated time there.
//
#define SVM_AP_ICR_TSC_WINDOW     4000000000ULL
#define SVM_AP_ICR_ICR_LO         0xFEE00300ULL
#define SVM_AP_ICR_ICR_HI         0xFEE00310ULL
#define SVM_AP_ICR_DELIVERY_START 6u
#define SVM_AP_ICR_MASK           ((UINT32)0x00FF0FFFFFu)  // bits 31:24 and 19:0

//
// TEST ONLY (the CI launcher's AP-start arm): the parked AP's APIC ID, learned
// from MP services (the same value the park's own SIPI was addressed to), is
// published at a fixed low page so the launcher does not have to guess it from
// the firmware's MADT.  The launcher writes its real-mode payload over the
// page after reading this record; nothing in the product path reads it.
//
#define SVM_AP_TEST_HINT_PAGE  0x0008F000u
#define SVM_AP_TEST_HINT_MAGIC 0x53415054u   // 'SAPT'
typedef struct {
  UINT32  Magic;
  UINT32  ApicId;
  UINT32  Vector;
  UINT32  Page;
} SVM_AP_TEST_HINT;

STATIC UINTN    mSvmApIcrArmedMask;    // per-CPU: this VMCB intercepts PAUSE|RDTSC
STATIC BOOLEAN  mSvmApIcrDone;         // the capture was decided (success or refusal)
STATIC BOOLEAN  mSvmApIcrSuccess;
STATIC UINT64   mSvmApIcrArmTsc;
STATIC UINT32   mSvmApIcrPolls;
STATIC UINT32   mSvmApIcrNarrowed;
STATIC UINT32   mSvmApIcrLastIcrLo;
STATIC UINT32   mSvmApIcrLastIcrHi;
STATIC UINT32   mSvmApIcrExitCode;
STATIC UINT64   mSvmApIcrExitRip;
STATIC UINT32   mSvmApIcrVv;
STATIC BOOLEAN  mSvmApIcrReported;
//
// Which APs' starts have been reported by the sender's exit path (a mask, so a
// second AP or a re-start is reported too - see SvmApIcrReportStart).
//
STATIC UINTN    mSvmApStartReported;
STATIC UINT32   mSvmApTraceShown[SVM_MAX_VCPU];  // trace entries already printed

// ===========================================================================
// The VV resolution cascade: scan -> cache -> capture -> pin.
//
// The parked AP's stub waits for `VvValid` in its status page.  Whoever
// publishes VV first starts that AP, so the tiers below are mutually
// exclusive for one AP and are tried in a fixed order.
//
//   Tier 1 SCAN    Read low *physical* memory (the driver is identity mapped,
//                  so no translation is involved) and identify the OS's own
//                  real-mode trampoline by structural identity.  This is a
//                  latency optimisation, not the primary mechanism: it is
//                  gated on a positively identified OS/build and must produce
//                  EXACTLY ONE candidate.
//   Tier 2 CACHE   A VV produced earlier in this boot by the scan or by the
//                  ICR capture.  Reuse neither reads the ICR nor scans.
//   Tier 3 CAPTURE The pre-existing bounded PAUSE/RDTSC sample of the ICR.
//   Tier 4 PIN     Nothing resolved: the AP stays parked, the one-CPU pin.
//
// The scan runs AT MOST ONCE per boot, at the first parked AP's `InitSeen`.
// The result is cached in the same slot the ICR capture publishes to (the
// AP's SVM_AP_PARK_STATUS), and `SvmApVvInvalidate()` clears both the cache
// and the "scan already ran" flag at a boot/resume boundary.
//
// A wrong scan result is the worst failure this file can produce - an AP
// executing arbitrary low memory - so the rule is: one match or refuse.
// ===========================================================================

//
// The scanned window: the RAM part below 1 MiB.  0xA0000..0xFFFFF is the
// VGA/ROM hole, not RAM, and neither OS places a real-mode trampoline there.
//
#define SVM_AP_SCAN_BASE       0x00000000ULL
#define SVM_AP_SCAN_LIMIT      0x000A0000ULL
#define SVM_AP_SCAN_STRIDE     0x00001000ULL

//
// The Windows low stub's page-relative fields (docs/SVM_AP_TRAMPOLINE.md
// section 4.4/4.5).  Only page-relative offsets are named; the block offsets
// drift between builds (22000.556 shifts them by -3), so the predicate checks
// the in-page pointers and their gap, never an absolute block address.
//
#define SVM_AP_WIN_LGDT_OFF    0x0EULL   // u32: P + 0x18
#define SVM_AP_WIN_BLOCK1_OFF  0x60ULL   // u32: a PA inside (P, P+0x1000)
#define SVM_AP_WIN_BLOCK1_LEN  0x64ULL   // u16: 0x30
#define SVM_AP_WIN_BLOCK2_OFF  0x66ULL   // u32: a PA inside (P, P+0x1000)
#define SVM_AP_WIN_BLOCK2_LEN  0x6AULL   // u16: 0x10
#define SVM_AP_WIN_LMSTUB_OFF  0x70ULL   // u64: HalpLMStub, a kernel VA
#define SVM_AP_WIN_VA_OFF      0x78ULL   // u64: the page's kernel VA (NOT P)
#define SVM_AP_WIN_STUB_OFF    0x650ULL  // the real-mode stub entry
#define SVM_AP_WIN_BLOCK_GAP   0x5EULL   // block2 - block1, in every build

//
// The Windows identification page: KUSER_SHARED_DATA.  It is mapped at the
// fixed kernel VA in every kernel address space and at the fixed user VA in
// every user address space; the probe tries both because a KVA-shadow (KPTI)
// kernel may drop the user alias.  Offsets from the ntddk/_KUSER_SHARED_DATA
// layout (verified against virtusproject's x64 20H2/2004/21H1 dumps).
//
#define SVM_AP_KUSER_KERNEL_VA   0xFFFFF78000000000ULL
#define SVM_AP_KUSER_USER_VA     0x000000007FFE0000ULL
#define SVM_AP_KUSER_VERSION_OFF 0x260ULL  // NtBuildNumber .. NtMinorVersion
#define SVM_AP_KUSER_VERSION_LEN 0x14ULL
#define SVM_AP_KUSER_ROOT_OFF    0x030ULL  // NtSystemRoot[260]
#define SVM_AP_KUSER_ROOT_LEN    20ULL     // 10 WCHARs: "C:\WINDOWS" + NUL

#define SVM_AP_VV_SRC_NONE     0u
#define SVM_AP_VV_SRC_SCAN     1u
#define SVM_AP_VV_SRC_ICR      2u
#define SVM_AP_VV_SRC_CACHE    3u

#define SVM_AP_VV_OS_NONE      0u
#define SVM_AP_VV_OS_WINDOWS   1u
#define SVM_AP_VV_OS_LINUX     2u

#define SVM_AP_VV_MIN_BUILD    19041u
#define SVM_AP_VV_MAX_BUILD    26100u
#define SVM_AP_VV_ARCH_AMD64   9u        // PROCESSOR_ARCHITECTURE_AMD64
#define SVM_AP_VV_PRODUCT_NT   1u        // VER_NT_WORKSTATION

STATIC BOOLEAN  mSvmApVvScanDone;      // the once-per-boot scan was attempted
STATIC BOOLEAN  mSvmApVvCacheValid;    // a VV for this boot is known
STATIC UINT32   mSvmApVvCacheVv;       // that VV
STATIC UINT32   mSvmApVvCacheSrc;      // SVM_AP_VV_SRC_SCAN or _ICR
STATIC UINT32   mSvmApVvScans;         // scan attempts (evidence)
STATIC UINT32   mSvmApVvIcrReads;      // ICR reads performed (evidence)
STATIC UINT32   mSvmApVvPublishes;     // VV publications (evidence)

//
// NMI doorbell state.  The AP writes DoorbellSeq in its status page before it
// writes its LAPIC ICR; the sender's host consumes exactly one #VMEXIT(0x61)
// per outstanding sequence.  Everything else is a real NMI and is forwarded.
//
STATIC BOOLEAN  mSvmApDoorbellCapable;  // the APs can ring the sender
STATIC BOOLEAN  mSvmApDoorbellEnable;   // the sender's host NMI gate is usable
STATIC UINT32   mSvmApBspApicId;        // the sender's initial xAPIC ID
STATIC UINT32   mSvmApNmiExits;         // #VMEXIT(0x61) observed here
STATIC UINT32   mSvmApRealForwarded;    // real NMIs injected into the guest
STATIC BOOLEAN  mSvmApNmiReported;      // one informational line per mode

/**
  Return the status record for one CPU.  Vcpu->Data is the per-CPU data page
  SvmVcpuPrepare allocated from runtime memory below 4 GiB; the driver runs
  identity-mapped, so the virtual address and the physical address the stub
  receives are the same page.
**/
STATIC
SVM_AP_PARK_STATUS *
SvmApStatus (
  IN UINTN  CpuIndex
  )
{
  if ((CpuIndex >= SVM_MAX_VCPU) || (gSvmVcpu[CpuIndex].Data == NULL)) {
    return NULL;
  }
  return (SVM_AP_PARK_STATUS *)gSvmVcpu[CpuIndex].Data;
}

/**
  Write a fixed ASCII marker to one 16550 port without DebugLib.  In the
  launched guest each byte is an I/O exit that the existing IOPM handler
  forwards to the host UART, which is exactly what the park evidence needs: a
  marker that does not depend on the DEBUG print mask or on the firmware's
  serial driver state.

  COM2 carries the driver's own evidence; COM1 is also written once, after a
  successful park, so the ordering "firmware AP handshake -> park -> loader's
  post-ExitBootServices line" is visible in the loader's own capture instead of
  being an inference across two files.
**/
STATIC
VOID
SvmApSerialPort (
  IN UINT16       Base,
  IN CONST CHAR8  *Text
  )
{
  UINTN  Spin;

  while (*Text != '\0') {
    //
    // Wait for THRE before each byte.  The host 16550 behind the IOPM
    // emulation is the same device the firmware's serial library polls; a
    // raw burst without this check loses characters (and can stall the
    // notification behind a full transmitter).
    //
    for (Spin = 0; Spin < 1000000u; Spin++) {
      if ((IoRead8 ((UINT16)(Base + 5)) & 0x20u) != 0) {
        break;
      }
      CpuPause ();
    }
    IoWrite8 (Base, (UINT8)*Text);
    Text++;
  }
}

VOID
SvmApSerial (
  IN CONST CHAR8  *Text
  )
{
  SvmApSerialPort (0x2F8, Text);
}

/**
  Fill one 16-bit real-mode segment record (the AP is reset into real mode).
**/
STATIC
VOID
SvmApFillRealModeSegment (
  IN OUT SVM_SEGMENT  *Segment,
  IN     UINT16        Attributes
  )
{
  Segment->Selector = 0;
  Segment->Attrib   = Attributes;
  Segment->Limit    = 0xFFFFu;
  Segment->Base     = 0;
}

/**
  Build the AP's park VMCB.

  The guest is the receiver shape of docs/SVM_DESIGN.md section 17.1: CR0 =
  0x10 (ET only, PE=0, PG=0), 16-bit segments, CS.base = the AP's code page,
  RIP = 0.  The code page holds `vmmcall; hlt`.

  Intercepts: INIT (bit 3) and VMMCALL (bit 33).  HLT is deliberately NOT
  intercepted - the final state is a halted guest, not an exit loop.  There is
  no I/O, MSR, CR or exception intercept: the guest executes two instructions
  and never touches any of them, and a smaller intercept set is one less way
  for the park to produce an unexpected exit.
**/
STATIC
VOID
SvmApBuildParkVmcb (
  IN UINTN  CpuIndex
  )
{
  SVM_VCPU  *Vcpu;
  SVM_VMCB  *Vmcb;
  UINT8     *Code;

  Vcpu = &gSvmVcpu[CpuIndex];
  Vmcb = Vcpu->Vmcb;
  Code = Vcpu->Code;
  if ((Vmcb == NULL) || (Code == NULL)) {
    return;
  }

  ZeroMem (Vmcb, SVM_VMCB_SIZE);

  Vmcb->Control.Intercept           = SVM_INTERCEPT_INIT |
                                      SVM_INTERCEPT_VMMCALL;
  Vmcb->Control.InterceptExceptions = 0;
  Vmcb->Control.IopmBasePa          = 0;
  Vmcb->Control.MsrpmBasePa         = 0;
  Vmcb->Control.GuestAsid           = (UINT32)CpuIndex + 1;  // 0 = host
  Vmcb->Control.TlbControl          = 1;                     // flush stale TLB
  Vmcb->Control.ExitCode            = SVM_EXIT_INVALID;

  SvmApFillRealModeSegment (&Vmcb->Save.Es, 0x0092);
  SvmApFillRealModeSegment (&Vmcb->Save.Ss, 0x0092);
  SvmApFillRealModeSegment (&Vmcb->Save.Ds, 0x0092);
  SvmApFillRealModeSegment (&Vmcb->Save.Fs, 0x0092);
  SvmApFillRealModeSegment (&Vmcb->Save.Gs, 0x0092);
  SvmApFillRealModeSegment (&Vmcb->Save.Cs, 0x009A);
  Vmcb->Save.Cs.Base = Vcpu->Published.CodePhysical;

  Vmcb->Save.Gdtr.Base = 0;
  Vmcb->Save.Gdtr.Limit = 0;
  Vmcb->Save.Idtr.Base = 0;
  Vmcb->Save.Idtr.Limit = 0;
  Vmcb->Save.Ldtr.Base = 0;
  Vmcb->Save.Ldtr.Limit = 0;
  Vmcb->Save.Tr.Attrib = 0x008Bu;      // a busy 32-bit TSS is required
  Vmcb->Save.Tr.Limit  = 0x0067u;
  Vmcb->Save.Tr.Base   = 0;

  Vmcb->Save.Cpl    = 0;
  Vmcb->Save.Cr0    = 0x00000010u;     // ET only: PE=0, PG=0
  Vmcb->Save.Cr3    = 0;
  Vmcb->Save.Cr4    = 0;
  Vmcb->Save.Efer   = SVM_EFER_SVME;
  Vmcb->Save.Rflags = 0x00000002u;     // IF=0
  Vmcb->Save.Rip    = 0;
  Vmcb->Save.Rsp    = 0x00001000u;
  Vmcb->Save.Rax    = 0;
  Vmcb->Save.Dr6    = 0xFFFF0FF0u;
  Vmcb->Save.Dr7    = 0x00000400u;

  //
  // The guest's only code.  `vmmcall` is 0F 01 D9; `hlt` is F4.  Both are
  // fetched from Vcpu->Published.CodePhysical with paging off, so this copy is
  // what the AP executes.
  //
  Code[0] = 0x0Fu;
  Code[1] = 0x01u;
  Code[2] = 0xD9u;
  Code[3] = 0xF4u;

  MemoryFence ();
}

/**
  MP-services procedure: run on each AP at driver init.  This is the
  "pre-stage" half.  It enables SVM on the AP, proves EFER.SVME reads back,
  and builds the AP's VMCB; then it restores EFER and clears VM_HSAVE_PA so
  the firmware continues to run natively until the EBS park.  It deliberately
  does not call SvmDisable(): that helper executes STGI, and the AP park path
  must never take a pending INIT.

  The AP returns to MP services after this.  The VMCB and the code page stay
  in runtime memory, and the low-memory stub rebuilds the SVM state after the
  firmware's EBS INIT resets the AP.
**/
STATIC
VOID
EFIAPI
SvmApStageEntry (
  IN OUT VOID  *Buffer
  )
{
  UINTN                CpuIndex;
  SVM_VCPU             *Vcpu;
  SVM_AP_PARK_STATUS   *Status;
  UINT64               SavedEfer;
  EFI_STATUS           EnableStatus;

  (VOID)Buffer;

  CpuIndex = VmxGetCurrentCpuIndex ();
  if ((CpuIndex == 0) || (CpuIndex >= mSvmApMachineCpus) ||
      (CpuIndex >= SVM_MAX_VCPU)) {
    return;
  }

  Vcpu   = &gSvmVcpu[CpuIndex];
  Status = SvmApStatus (CpuIndex);
  if ((Status == NULL) || (Vcpu->Vmcb == NULL)) {
    return;
  }

  ZeroMem (Status, sizeof (*Status));
  SvmApBuildParkVmcb (CpuIndex);

  SavedEfer = 0;
  EnableStatus = SvmEnable (Vcpu->Published.HsavedPhysical, &SavedEfer);
  if (EFI_ERROR (EnableStatus)) {
    Status->StageStatus = EnableStatus;
    return;
  }

  Status->EferSvme = (UINT32)(((AsmReadMsr64 (SVM_MSR_EFER) &
                                SVM_EFER_SVME) != 0) ? 1 : 0);

  //
  // Return the AP to the firmware exactly as it was, except for the VMCB
  // contents.  Clearing VM_HSAVE_PA is deliberate: until the EBS park this
  // CPU must not look like a runnable VMM, and a stale HSAVE pointer is one
  // more thing an SMI or a stray VMRUN could use.
  //
  AsmWriteMsr64 (SVM_MSR_VM_HSAVE_PA, 0);
  AsmWriteMsr64 (SVM_MSR_EFER, SavedEfer);

  Status->Staged = 1;
}

/**
  Read the firmware's own low-memory reservations and reserve the two pages the
  park stub and its canary live in.

  The rule is stated where the SVM_AP_LOW_* constants are defined.  Both pages
  are allocated with AllocateAddress at the derived base, so the address the
  debug line prints is exactly the address the stub uses, and a page the memory
  map claims is free but the firmware actually owns cannot be taken silently:
  the allocation would either fail or the explicit overlap checks below would
  refuse it.

  @param[out] StubPa      Receives the first of the two reserved pages.
  @param[out] EbdaBase    Receives the measured EBDA base (0 when there is none).
  @param[out] Ceiling     Receives the derived page-aligned ceiling.

  @retval EFI_SUCCESS            Two consecutive pages were reserved.
  @retval EFI_OUT_OF_RESOURCES   No pair of free pages fits the rule.
**/
STATIC
EFI_STATUS
SvmApSelectStubPages (
  OUT EFI_PHYSICAL_ADDRESS  *StubPa,
  OUT UINT64                *EbdaBase,
  OUT UINT64                *Ceiling
  )
{
  EFI_STATUS             Status;
  UINTN                  MapSize;
  UINTN                  MapKey;
  UINTN                  DescSize;
  UINT32                 DescVersion;
  EFI_MEMORY_DESCRIPTOR  *Map;
  EFI_MEMORY_DESCRIPTOR  *Desc;
  UINTN                  Count;
  UINTN                  Index;
  UINT64                 Ebda;
  UINT64                 MemBytes;
  UINT64                 Limit;
  UINT64                 PagePa;
  UINTN                  Page;
  BOOLEAN                Free[SVM_AP_LOW_PAGES];
  EFI_PHYSICAL_ADDRESS   Address;

  if ((StubPa == NULL) || (EbdaBase == NULL) || (Ceiling == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  *StubPa   = 0;
  *EbdaBase = 0;
  *Ceiling  = 0;

  //
  // The firmware's own low-memory reservations, measured rather than assumed.
  // A real-mode EBDA base is a segment; BDA 0x40E holds it.  Values below
  // 0x80000 are not an EBDA (0 is the common "no EBDA" value).
  //
  Ebda = ((UINT64)(*(UINT16 *)(UINTN)0x40E)) << 4;
  *EbdaBase = Ebda;

  Limit = SVM_AP_LOW_LIMIT;
  if ((Ebda >= SVM_AP_EBDA_MIN) && (Ebda < Limit)) {
    Limit = Ebda & ~(UINT64)(EFI_PAGE_SIZE - 1);
  }
  MemBytes = (UINT64)(*(UINT16 *)(UINTN)0x413) * 1024ULL;
  if ((MemBytes >= SVM_AP_LOW_FIRST) && (MemBytes < Limit)) {
    Limit = MemBytes & ~(UINT64)(EFI_PAGE_SIZE - 1);
  }
  *Ceiling = Limit;

  ZeroMem (Free, sizeof (Free));

  //
  // Mark every 4 KiB page the firmware reports as free conventional memory.
  // GetMemoryMap is a boot service; this runs at driver entry, before the
  // launch, and the map is read-only here.
  //
  MapSize = 0;
  Status  = gBS->GetMemoryMap (&MapSize, NULL, &MapKey, &DescSize,
                               &DescVersion);
  if (Status != EFI_BUFFER_TOO_SMALL) {
    return EFI_ERROR (Status) ? Status : EFI_DEVICE_ERROR;
  }
  MapSize += 8 * DescSize;
  Map = AllocatePool (MapSize);
  if (Map == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  Status = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVersion);
  if (EFI_ERROR (Status)) {
    FreePool (Map);
    return Status;
  }

  Count = MapSize / DescSize;
  for (Index = 0; Index < Count; Index++) {
    Desc = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Map + Index * DescSize);
    if (Desc->Type != EfiConventionalMemory) {
      continue;
    }
    for (PagePa = Desc->PhysicalStart;
         PagePa < Desc->PhysicalStart + Desc->NumberOfPages * EFI_PAGE_SIZE;
         PagePa += EFI_PAGE_SIZE) {
      if (PagePa >= Limit) {
        break;
      }
      if (PagePa < SVM_AP_LOW_FIRST) {
        continue;
      }
      if ((PagePa + EFI_PAGE_SIZE > SVM_AP_LOADER_PT_LO) &&
          (PagePa < SVM_AP_LOADER_PT_HI)) {
        continue;
      }
      Free[PagePa / EFI_PAGE_SIZE] = TRUE;
    }
  }
  FreePool (Map);

  //
  // Highest pair of consecutive free pages, scanning down from the ceiling.
  //
  for (Page = (UINTN)(Limit / EFI_PAGE_SIZE) - 1; Page > SVM_AP_FIRST_PAGE;
       Page--) {
    if (Free[Page - 1] && Free[Page]) {
      break;
    }
  }
  if (Page <= SVM_AP_FIRST_PAGE) {
    return EFI_OUT_OF_RESOURCES;
  }

  Address = (EFI_PHYSICAL_ADDRESS)(Page - 1) * EFI_PAGE_SIZE;
  Status  = gBS->AllocatePages (AllocateAddress, EfiReservedMemoryType, 2,
                                &Address);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  if (Address != (EFI_PHYSICAL_ADDRESS)(Page - 1) * EFI_PAGE_SIZE) {
    gBS->FreePages (Address, 2);
    return EFI_DEVICE_ERROR;
  }

  //
  // Belt and braces: the derivation above already excludes each of these, so a
  // failure here means the memory map and the firmware's own conventions
  // disagree - refuse the arm rather than trust the page.
  //
  if (((Address & (EFI_PAGE_SIZE - 1)) != 0) ||
      (Address < SVM_AP_LOW_FIRST) ||
      (Address + 2 * EFI_PAGE_SIZE > Limit) ||
      ((Address + 2 * EFI_PAGE_SIZE > SVM_AP_LOADER_PT_LO) &&
       (Address < SVM_AP_LOADER_PT_HI)) ||
      ((Ebda >= SVM_AP_EBDA_MIN) && (Ebda < SVM_AP_LOW_LIMIT) &&
       (Address + 2 * EFI_PAGE_SIZE > Ebda))) {
    gBS->FreePages (Address, 2);
    return EFI_DEVICE_ERROR;
  }

  *StubPa = Address;
  return EFI_SUCCESS;
}

/**
  Reserve two pages below 1 MiB, copy the stub and the canary into them, and
  patch the fields whose values only exist at run time.  Both pages are
  EfiReservedMemoryType: the AP's post-#VMEXIT host RIP lives in the stub page,
  so the OS must never be able to reuse it.
**/
STATIC
EFI_STATUS
SvmApInstallStub (
  VOID
  )
{
  EFI_STATUS            Status;
  EFI_PHYSICAL_ADDRESS  Address;
  UINT64                EbdaBase;
  UINT64                Ceiling;
  UINTN                 Cpu;
  SVM_AP_PARK_ENTRY     *Entry;
  SVM_AP_PARK_STATUS    *ParkStatus;

  Address  = 0;
  EbdaBase = 0;
  Ceiling  = 0;
  Status   = SvmApSelectStubPages (&Address, &EbdaBase, &Ceiling);
  if (EFI_ERROR (Status) || (Address == 0)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM AP: no free pair of pages below 0x%Lx for the park "
            "stub after excluding the EBDA (BDA 0x40E=0x%04x) and the loader "
            "page tables (0x%Lx..0x%Lx): %r - refusing to arm\n",
            Ceiling, (UINT32)(*(UINT16 *)(UINTN)0x40E),
            (UINT64)SVM_AP_LOADER_PT_LO, (UINT64)SVM_AP_LOADER_PT_HI,
            Status));
    return EFI_OUT_OF_RESOURCES;
  }

  mSvmApStubPa = Address;
  mSvmApCanaryPa = Address + EFI_PAGE_SIZE;
  mSvmApStub   = (UINT8 *)(UINTN)mSvmApStubPa;
  mSvmApCanary = (UINT8 *)(UINTN)mSvmApCanaryPa;

  ZeroMem (mSvmApStub, EFI_PAGE_SIZE);
  CopyMem (mSvmApStub, mSvmApParkMain, SVM_AP_PARK_MAIN_SIZE);
  ZeroMem (mSvmApCanary, EFI_PAGE_SIZE);
  CopyMem (mSvmApCanary, mSvmApParkCanary, SVM_AP_PARK_CANARY_SIZE);

  //
  // Segment selector whose base is the page itself: a 16-bit real-mode
  // segment limit is 64 KiB, and every offset the stub uses is inside the
  // page.
  //
  *(UINT16 *)(mSvmApStub + SVM_AP_PARK_OFF_TRAMP_SEG) =
    (UINT16)(mSvmApStubPa >> 4);
  *(UINT32 *)(mSvmApStub + SVM_AP_PARK_OFF_PM_FAR) =
    (UINT32)(mSvmApStubPa + SVM_AP_PARK_OFF_PM_ENTRY);
  *(UINT32 *)(mSvmApStub + SVM_AP_PARK_OFF_PM_ESP) =
    (UINT32)(mSvmApStubPa + SVM_AP_STUB_STACK_TOP);
  *(UINT32 *)(mSvmApStub + SVM_AP_PARK_OFF_TABLE_BASE) =
    (UINT32)(mSvmApStubPa + SVM_AP_PARK_OFF_TABLE);
  *(UINT32 *)(mSvmApStub + SVM_AP_PARK_OFF_TABLE_COUNT) =
    (UINT32)mSvmApTableCount;
  *(UINT32 *)(mSvmApStub + SVM_AP_PARK_OFF_GDTDESC_BASE) =
    (UINT32)(mSvmApStubPa + SVM_AP_PARK_OFF_GDT);

  //
  // The 64-bit handoff's far pointer: the 64-bit entry is inside this page, so
  // it only needs this page's physical address plus the assembled offset.
  //
  *(UINT32 *)(mSvmApStub + SVM_AP_PARK_OFF_RUN_FAR) =
    (UINT32)(mSvmApStubPa + SVM_AP_PARK_OFF_HOST64);


  //
  // The canary is a separate SIPI vector.  If a SIPI is ever accepted while
  // the AP is parked, the AP runs this page natively and increments the
  // counter; the BSP checks it after the synthetic INIT.
  //
  *(UINT16 *)(mSvmApCanary + SVM_AP_PARK_OFF_CANARY_SEG) =
    (UINT16)(mSvmApCanaryPa >> 4);
  *(UINT16 *)(mSvmApCanary + SVM_AP_PARK_OFF_CANARY_COUNTER) = 0;

  for (Cpu = 1; Cpu < mSvmApMachineCpus; Cpu++) {
    ParkStatus = SvmApStatus (Cpu);
    Entry = (SVM_AP_PARK_ENTRY *)(mSvmApStub + SVM_AP_PARK_OFF_TABLE) +
            (Cpu - 1);
    Entry->ApicId      = mSvmApApicId[Cpu];
    Entry->VmcbPa      = (UINT32)gSvmVcpu[Cpu].Published.VmcbPhysical;
    Entry->HsavePa     = (UINT32)gSvmVcpu[Cpu].Published.HsavedPhysical;
    Entry->StatusPa    = (UINT32)gSvmVcpu[Cpu].Published.DataPhysical;
    //
    // The host context the stub constructs after the AP's first INIT: the
    // VMM's identity map (so the driver's own 64-bit code and this page are
    // both addressable), this CPU's host stack, and the C entry in the
    // relocated copy - the same image whose dispatcher the BSP's exits run
    // from, so an AP's exits are dispatched by exactly the BSP's code.
    //
    Entry->IdentityCr3 = (UINT32)SvmHostIdentityPml4Physical ();
    Entry->HostStackTop = (UINT32)(UINTN)gSvmVcpu[Cpu].HostStackTop;
    Entry->RunEntry =
      (UINT32)SvmHostRelocated ((UINTN)(UINTN)SvmApGuestEntry);
    Entry->EntryPa     = (UINT32)(mSvmApStubPa + SVM_AP_PARK_OFF_TABLE +
                                  (Cpu - 1) * sizeof (SVM_AP_PARK_ENTRY));
    mSvmApStatusPa[Cpu] = gSvmVcpu[Cpu].Published.DataPhysical;
    if (ParkStatus == NULL) {
      return EFI_DEVICE_ERROR;
    }
    ParkStatus->ApicId = mSvmApApicId[Cpu];
  }


  MemoryFence ();

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] SVM AP: low memory - EBDA base 0x%Lx (BDA 0x40E=0x%04x, "
          "BDA 0x413=%u KiB), usable ceiling 0x%Lx; loader image/page tables "
          "0x%Lx..0x%Lx excluded; park stub at 0x%Lx (SIPI vector 0x%02x), "
          "canary at 0x%Lx (SIPI vector 0x%02x), %lu parameter entr(ies); both "
          "EfiReservedMemoryType, no EBDA/loader overlap\n",
          EbdaBase, (UINT32)(*(UINT16 *)(UINTN)0x40E),
          (UINT32)(*(UINT16 *)(UINTN)0x413), Ceiling,
          (UINT64)SVM_AP_LOADER_PT_LO, (UINT64)SVM_AP_LOADER_PT_HI,
          (UINT64)mSvmApStubPa, (UINT32)(mSvmApStubPa >> 12),
          (UINT64)mSvmApCanaryPa, (UINT32)(mSvmApCanaryPa >> 12),
          (UINT64)mSvmApTableCount));

  return EFI_SUCCESS;
}

/**
  Pre-stage every AP and register the EBS park notification.  Called from
  SvmArmDeferredLaunch() at driver init, where boot services (and therefore MP
  services and page allocation) are still available.

  A failure here is a refusal to arm: the launch is not attempted, so the OS
  continues natively with no hypervisor at all rather than with a virtualized
  BSP and native APs.
**/
EFI_STATUS
SvmApPrepareLaunch (
  VOID
  )
{
  EFI_STATUS                Status;
  EFI_MP_SERVICES_PROTOCOL  *MpServices;
  EFI_PROCESSOR_INFORMATION Info;
  UINTN                     NumCpus;
  UINTN                     Cpu;
  SVM_AP_PARK_STATUS        *ParkStatus;

  if (mSvmApPrepared) {
    return EFI_SUCCESS;
  }

  //
  // A new boot/resume boundary: no cached VV and no "the scan already ran"
  // flag may survive from a previous trampoline.  On S3 the firmware re-runs
  // this driver after the reset, so this call is the invalidation the OS's
  // re-run AP bring-up needs; a future SVM S3 re-arm path must call it too.
  //
  SvmApVvInvalidate ("boot");

  mSvmApMachineCpus = 1;
  mSvmApStagedMask  = 0;
  mSvmApParkedMask  = 0;
  mSvmApTableCount  = 0;

  Status = gBS->LocateProtocol (
                  &gEfiMpServiceProtocolGuid,
                  NULL,
                  (VOID **)&MpServices
                  );
  if (EFI_ERROR (Status) || (MpServices == NULL)) {
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] SVM AP: MP services not available (%r); this machine "
            "is treated as one CPU and no AP is staged\n", Status));
    mSvmApPrepared = TRUE;
    return EFI_SUCCESS;
  }

  NumCpus = VmxInitApicIdMap (MpServices);
  if (NumCpus > SVM_MAX_VCPU) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM AP: MP services reports %lu CPUs, above the "
            "backend's %u-vCPU limit - refusing to arm\n",
            (UINT64)NumCpus, (UINT32)SVM_MAX_VCPU));
    return EFI_UNSUPPORTED;
  }
  mSvmApMachineCpus = NumCpus;

  //
  // The BSP's own xAPIC ID: the pin's first entry and the doorbell's sender.
  // Read here, at driver entry, because the pin and the AP stub both need it
  // and neither may call CPUID at run time (the pin runs after EBS).
  //
  {
    UINT32  Ebx;

    AsmCpuid (1, NULL, &Ebx, NULL, NULL);
    mSvmApBspApicId = (Ebx >> 24) & 0xFFu;
  }

  if (NumCpus > 1) {
    if ((NumCpus - 1) > SVM_AP_TABLE_MAX) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] SVM AP: %lu APs exceed the stub's %u-entry table - "
              "refusing to arm\n",
              (UINT64)(NumCpus - 1), (UINT32)SVM_AP_TABLE_MAX));
      return EFI_UNSUPPORTED;
    }

    for (Cpu = 1; Cpu < NumCpus; Cpu++) {
      if (EFI_ERROR (MpServices->GetProcessorInfo (MpServices, Cpu, &Info))) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] SVM AP: CPU%lu has no MP processor information - "
                "refusing to arm\n", (UINT64)Cpu));
        return EFI_DEVICE_ERROR;
      }
      if (Info.ProcessorId > 0xFF) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] SVM AP: CPU%lu APIC ID 0x%Lx does not fit the "
                "xAPIC 8-bit destination field - refusing to arm\n",
                (UINT64)Cpu, (UINT64)Info.ProcessorId));
        return EFI_UNSUPPORTED;
      }
      mSvmApApicId[Cpu] = (UINT32)Info.ProcessorId;

      Status = SvmVcpuPrepareForLaunch (Cpu);
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] SVM AP: cannot prepare CPU%lu's VMCB/HSAVE: %r - "
                "refusing to arm\n", (UINT64)Cpu, Status));
        return Status;
      }

      Status = MpServices->StartupThisAP (
                             MpServices,
                             SvmApStageEntry,
                             Cpu,
                             NULL,             // blocking: it must finish
                             5000000,          // 5 s
                             NULL,
                             NULL
                             );
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] SVM AP: CPU%lu could not run the staging step: %r "
                "- refusing to arm\n", (UINT64)Cpu, Status));
        return Status;
      }

      ParkStatus = SvmApStatus (Cpu);
      if ((ParkStatus == NULL) || (ParkStatus->Staged == 0) ||
          (ParkStatus->EferSvme == 0)) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] SVM AP: CPU%lu staging FAILED (status=%r svme=%u) - "
                "refusing to arm\n", (UINT64)Cpu,
                ParkStatus == NULL ? EFI_NOT_FOUND : ParkStatus->StageStatus,
                ParkStatus == NULL ? 0 : ParkStatus->EferSvme));
        return EFI_DEVICE_ERROR;
      }
      mSvmApStagedMask |= ((UINTN)1 << Cpu);

      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] SVM AP: CPU%lu APIC %u pre-staged - EFER.SVME=%u "
              "read back, VMCB=0x%Lx HSAVE=0x%Lx built, EFER restored so the "
              "firmware keeps running this AP natively until EBS\n",
              (UINT64)Cpu, mSvmApApicId[Cpu], ParkStatus->EferSvme,
              gSvmVcpu[Cpu].Published.VmcbPhysical,
              gSvmVcpu[Cpu].Published.HsavedPhysical));
    }

    mSvmApTableCount = NumCpus - 1;
    Status = SvmApInstallStub ();
    if (EFI_ERROR (Status)) {
      return Status;
    }

    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] SVM AP: %lu AP(s) pre-staged; park runs after the "
            "firmware's ExitBootServices handshake returns\n",
            (UINT64)mSvmApTableCount));
  }

  //
  // The NMI doorbell needs a host gate on the sender.  The driver installs a
  // 4 KiB IDT copy whose vector 2 points at the relocated NMI handler; the
  // live IDT must fit that copy and must have a vector 2 slot.  Decide here,
  // while a refusal can still be logged and the launch left unarmed, and make
  // the same decision visible to the guest-side park (which writes it into
  // every AP's status page).  No gate means no doorbell: the AP does not ring
  // and the capture keeps its opportunistic arming only.
  //
  if (mSvmApTableCount != 0) {
    IA32_DESCRIPTOR  Idtr;

    AsmReadIdtr (&Idtr);
    mSvmApDoorbellEnable = (BOOLEAN)((Idtr.Limit >= 0x2Fu) &&
                                     (Idtr.Limit <= 0xFFFu));
    mSvmApDoorbellCapable = mSvmApDoorbellEnable;
    if (mSvmApDoorbellEnable) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] SVM AP: NMI doorbell armed - sender APIC ID %u, "
              "host IDT limit 0x%x fits the 4 KiB gate copy\n",
              mSvmApBspApicId, (UINT32)Idtr.Limit));
    } else {
      DEBUG ((DEBUG_WARN,
              "[Sse42Hv] SVM AP: host IDT limit 0x%x cannot carry the NMI "
              "doorbell gate - the APs will not ring and the ICR capture "
              "keeps only its opportunistic arm\n", (UINT32)Idtr.Limit));
    }
  }

  mSvmApPrepared = TRUE;
  return EFI_SUCCESS;
}

/**
  Busy-wait for a number of milliseconds.

  On hardware this uses the calibrated TSC - a real wall-clock reference
  measured at boot against the ACPI PM timer or CPUID.15H/16H.  Under the
  Bochs rig the calibration is rejected (the virtual TSC advances at the
  instruction rate, not at a CPU frequency), so a TSC wait there is wildly
  slower than real time (a 10 ms wait stretched to tens of seconds).  The
  fixed pause count is the RIG FALLBACK only: it is not a hardware time base
  (PAUSE latency is implementation-defined), so it must not be what the
  silicon path depends on.

  The wait only spaces the architectural INIT-SIPI-SIPI sequence.
**/
STATIC
VOID
SvmApWaitMs (
  IN UINT32  Milliseconds
  )
{
  UINTN   Spin;
  UINT64  Deadline;

  if (Sse42HvTscIsCalibrated ()) {
    Deadline = AsmReadTsc () + Sse42HvTscMsToTicks (Milliseconds);
    while ((INT64)(AsmReadTsc () - Deadline) < 0) {
      CpuPause ();
    }
    return;
  }

  for (Spin = 0; Spin < (UINTN)Milliseconds * 200000u; Spin++) {
    CpuPause ();
  }
}

/**
  Wait until a status field reaches a value, or the timeout expires.
**/
STATIC
BOOLEAN
SvmApWaitForValue (
  IN volatile UINT32  *Field,
  IN UINT32            Expected,
  IN UINT32            TimeoutMs
  )
{
  UINTN   Spin;
  UINT64  Deadline;

  //
  // A real TSC when the boot calibration found one; otherwise the rig's fixed
  // pause budget (see SvmApWaitMs).  The loop returns as soon as the field
  // reaches the value; the bound only decides how long a failed park is given
  // before it is called a failure.
  //
  if (Sse42HvTscIsCalibrated ()) {
    Deadline = AsmReadTsc () + Sse42HvTscMsToTicks (TimeoutMs);
    for (;;) {
      if (*Field == Expected) {
        return TRUE;
      }
      if ((INT64)(AsmReadTsc () - Deadline) >= 0) {
        break;
      }
      CpuPause ();
    }
    return (BOOLEAN)(*Field == Expected);
  }

  for (Spin = 0; Spin < (UINTN)TimeoutMs * 200000u; Spin++) {
    if (*Field == Expected) {
      return TRUE;
    }
    CpuPause ();
  }
  return (BOOLEAN)(*Field == Expected);
}

/**
  Fail-closed stop for the post-launch half.  If an AP cannot be parked, the
  guest must not return to the OS: the OS would then run on a virtualized BSP
  with a native AP it cannot see (the MADT pin) but that firmware or an SMI
  could still use.  Halt the BSP inside the guest instead.

  The marker is direct COM2 I/O, not DEBUG: this function runs in the launch
  guest, where a serial-library DEBUG write has hung (the UART readiness poll
  behind the IOPM emulation); the halt and the marker must not depend on it.
**/
STATIC
VOID
SvmApFailClosed (
  IN CONST CHAR8  *Why
  )
{
  (VOID)Why;
  SvmApSerial ("[AP-FAIL]");
  CpuDeadLoop ();
}

/**
  Park every AP.  Called from the gBS->ExitBootServices wrapper *after* the
  original ExitBootServices has returned, i.e. after the firmware's own EBS
  notification (CpuDxe's MpInitChangeApLoopCallback) has completed its
  INIT-SIPI handshake with the native APs.  That ordering is what makes this
  path safe: parking earlier would swallow the firmware's INIT and the
  handshake would wait forever.

  From here the BSP sends every AP its own INIT-SIPI-SIPI to the stub,
  verifies the park handshake, then sends a synthetic INIT and a canary SIPI
  to prove the pending-INIT disposition and the dropped SIPI.

  All evidence is written with SvmApSerial, not DEBUG: inside the launch guest
  a DEBUG line goes through the serial library's readiness poll, which is an
  I/O exit per poll and was measured to stall this notification.
**/
VOID
SvmApParkAfterEbs (
  VOID
  )
{
  UINTN                Cpu;
  UINTN                Parked;
  UINTN                Failed;
  SVM_AP_PARK_STATUS   *Status;
  UINT32               InitSeenBefore;
  UINT32               CanaryBefore;
  EFI_STATUS           IpiStatus;
  UINT8                StubVector;
  UINT8                CanaryVector;

  if (mSvmApAllParked || !mSvmApPrepared || (mSvmApMachineCpus <= 1)) {
    return;
  }

  SvmApSerial ("\r\n[AP-EBS]\r\n");
  StubVector   = (UINT8)(mSvmApStubPa >> 12);
  CanaryVector = (UINT8)(mSvmApCanaryPa >> 12);
  Parked       = 0;
  Failed       = 0;

  //
  // Phase 1: wake each AP at the driver's own vector and wait for the
  // VMMCALL handshake that proves it entered guest mode.
  //
  for (Cpu = 1; Cpu < mSvmApMachineCpus; Cpu++) {
    Status = SvmApStatus (Cpu);
    if ((Status == NULL) || ((mSvmApStagedMask & ((UINTN)1 << Cpu)) == 0)) {
      Failed++;
      continue;
    }

    ZeroMem (Status, sizeof (*Status));
    Status->ApicId = mSvmApApicId[Cpu];
    //
    // The NMI doorbell fields the low-memory stub reads on #VMEXIT(INIT).  The
    // enable bit mirrors the LIVE launch VMCB (the same physical page the copy
    // filled at VMRUN): if SvmHostInstallNmiGate() could not run,
    // SvmLaunchGuestPrepare() did not arm SVM_INTERCEPT_NMI and the AP does
    // not ring.  BspApicId is the xAPIC ID of the CPU that handles #VMEXIT(0x61).
    //
    Status->BspApicId = mSvmApBspApicId;
    Status->DoorbellEnable =
      ((gSvmVcpu[0].Vmcb != NULL) &&
       ((gSvmVcpu[0].Vmcb->Control.Intercept & SVM_INTERCEPT_NMI) != 0))
        ? 1u : 0u;

    IpiStatus = ApicSendInitIpi (mSvmApApicId[Cpu]);
    if (EFI_ERROR (IpiStatus)) {
      Failed++;
      continue;
    }
    SvmApWaitMs (10);

    IpiStatus = ApicSendSipi (mSvmApApicId[Cpu], StubVector);
    if (!EFI_ERROR (IpiStatus)) {
      SvmApWaitMs (1);
      IpiStatus = ApicSendSipi (mSvmApApicId[Cpu], StubVector);
    }
    if (EFI_ERROR (IpiStatus)) {
      Failed++;
      continue;
    }

    if (!SvmApWaitForValue (&Status->Parked, 1, 1000)) {
      SvmApSerial ("[AP-TIMEOUT]");
      Failed++;
      continue;
    }
    mSvmApParkedMask |= ((UINTN)1 << Cpu);
    SvmApSerial ("[AP-OK]");
    Parked++;
  }

  (VOID)Parked;

  if (Failed != 0) {
    SvmApFailClosed ("one or more APs did not park");
  }

  //
  // Phase 2: the synthetic INIT.  This is the OS's INIT against a parked AP:
  // #VMEXIT(INIT 0x63), INIT left pending, EFER.SVME still 1, and no STGI in
  // the stub, so no reset.  A SIPI afterwards must be dropped because the AP
  // is not in architectural INIT state; the canary page proves it.
  //
#if !SVM_AP_ICR_CAPTURE
  for (Cpu = 1; Cpu < mSvmApMachineCpus; Cpu++) {
    Status = SvmApStatus (Cpu);
    if ((Status == NULL) || ((mSvmApParkedMask & ((UINTN)1 << Cpu)) == 0)) {
      continue;
    }

    InitSeenBefore = Status->InitSeen;
    CanaryBefore   = *(volatile UINT16 *)(mSvmApCanary +
                                          SVM_AP_PARK_OFF_CANARY_COUNTER);

    IpiStatus = ApicSendInitIpi (mSvmApApicId[Cpu]);
    if (EFI_ERROR (IpiStatus)) {
      SvmApFailClosed ("synthetic INIT could not be sent");
    }
    SvmApWaitMs (10);

    if (!SvmApWaitForValue (&Status->InitSeen, InitSeenBefore + 1, 1000)) {
      SvmApFailClosed ("a parked AP did not take #VMEXIT(INIT)");
    }
    if (Status->ExitCode != SVM_EXIT_INIT) {
      SvmApFailClosed ("the AP left the INIT intercept path");
    }
    if (Status->EferSvme == 0) {
      SvmApFailClosed ("EFER.SVME was cleared after #VMEXIT(INIT)");
    }

    IpiStatus = ApicSendSipi (mSvmApApicId[Cpu], CanaryVector);
    if (EFI_ERROR (IpiStatus)) {
      SvmApFailClosed ("the canary SIPI could not be sent");
    }
    SvmApWaitMs (2);
    if (*(volatile UINT16 *)(mSvmApCanary +
                             SVM_AP_PARK_OFF_CANARY_COUNTER) != CanaryBefore) {
      SvmApFailClosed ("a SIPI to a parked AP was accepted (canary ran)");
    }

    SvmApSerial ("[AP-INIT-63-SIPIDROP]");
  }
#else
  //
  // The AP is halted inside its VMCB.  Its first physical INIT - the OS's
  // Init-Sipi-Sipi, or the CI launcher's stand-in - becomes #VMEXIT(INIT);
  // the stub publishes InitSeen and waits for the sender's VMM to capture VV.
  // Nothing is sent here: a synthetic INIT would consume the one pending INIT.
  //
  SvmApSerial ("[AP-INIT-INTERCEPT-ARMED]");
#endif
  (VOID)InitSeenBefore;
  (VOID)CanaryBefore;
  (VOID)CanaryVector;

  SvmApSerial ("[AP-PARKED]");
  //
  // One marker on the loader's own COM1 capture too: the loader prints its
  // post-ExitBootServices line there, so the capture shows "firmware AP
  // handshake (MpInitChangeApLoopCallback done!) -> [AP-PARKED] -> loader
  // continues" in order instead of requiring a cross-file inference.
  //
  SvmApSerialPort (0x3F8, "\r\n[AP-PARKED]\r\n");
  mSvmApAllParked = TRUE;

  //
  // TEST ONLY: publish the first parked AP's APIC ID where the CI launcher's
  // AP-start arm reads it.  This is the ID the park's SIPI was addressed to,
  // so the launcher does not depend on the firmware MADT's ID encoding.
  //
  if (mSvmApTableCount >= 1) {
    SVM_AP_TEST_HINT  *Hint;

    Hint = (SVM_AP_TEST_HINT *)(UINTN)SVM_AP_TEST_HINT_PAGE;
    Hint->Magic  = SVM_AP_TEST_HINT_MAGIC;
    Hint->ApicId = mSvmApApicId[1];
    Hint->Vector = 0x8F;
    Hint->Page   = SVM_AP_TEST_HINT_PAGE;
    MemoryFence ();
  }

  //
  // Publish the state the exit path needs into the relocated image copy.
  // Everything here was written after SvmHostPrepare made the copy, and the
  // exit path runs from that copy: without this sync it would read zeros and
  // could never arm the capture.  The status pages themselves are physical
  // memory shared by construction.
  //
  SvmHostSyncScalar (&mSvmApStatusPa, sizeof (mSvmApStatusPa));
  SvmHostSyncScalar (&mSvmApApicId, sizeof (mSvmApApicId));
  SvmHostSyncScalar (&mSvmApMachineCpus, sizeof (mSvmApMachineCpus));
  SvmHostSyncScalar (&mSvmApStagedMask, sizeof (mSvmApStagedMask));
  SvmHostSyncScalar (&mSvmApParkedMask, sizeof (mSvmApParkedMask));
  SvmHostSyncScalar (&mSvmApPrepared, sizeof (mSvmApPrepared));
  SvmHostSyncScalar (&mSvmApAllParked, sizeof (mSvmApAllParked));
  //
  // The VV cascade's boot state: the resolver runs in the exit path (the
  // relocated copy), so the invalidation SvmApPrepareLaunch performed must be
  // visible there, not just in the original image.
  //
  SvmHostSyncScalar (&mSvmApVvScanDone, sizeof (mSvmApVvScanDone));
  SvmHostSyncScalar (&mSvmApVvCacheValid, sizeof (mSvmApVvCacheValid));
  SvmHostSyncScalar (&mSvmApVvCacheVv, sizeof (mSvmApVvCacheVv));
  SvmHostSyncScalar (&mSvmApVvCacheSrc, sizeof (mSvmApVvCacheSrc));
  SvmHostSyncScalar (&mSvmApVvScans, sizeof (mSvmApVvScans));
  SvmHostSyncScalar (&mSvmApVvIcrReads, sizeof (mSvmApVvIcrReads));
  SvmHostSyncScalar (&mSvmApVvPublishes, sizeof (mSvmApVvPublishes));

  SvmApSerial ("[AP-RET]");
}

/**
  The CPU set this launch may advertise to the guest: the BSP plus every AP that
  is pre-staged into SVM and has the park/start stub installed.

  Returns 0 - meaning "only the BSP can be proven, use the one-CPU pin" - when
  the AP machinery is not armed (no MP services, an AP that failed staging, no
  stub page).  The caller then pins the MADT to the BSP as before, so a machine
  where the AP path is unavailable still boots one CPU under SVM rather than
  advertising CPUs it does not run.

  @param[out] ApicIds  Receives the APIC IDs, BSP first.
  @param[in]  MaxIds   Capacity of ApicIds.

  @return Number of APIC IDs written (0 = fall back to the BSP-only pin).
**/
UINTN
SvmApGuestCpuSet (
  OUT UINT32  *ApicIds,
  IN  UINTN    MaxIds
  )
{
  UINTN  Cpu;
  UINTN  Count;

  if ((ApicIds == NULL) || !mSvmApPrepared || (mSvmApMachineCpus == 0) ||
      (mSvmApMachineCpus > SVM_MAX_VCPU) || (mSvmApMachineCpus > MaxIds)) {
    return 0;
  }
  if (mSvmApMachineCpus == 1) {
    ApicIds[0] = mSvmApBspApicId;
    return 1;
  }
  if ((mSvmApStubPa == 0) ||
      (mSvmApTableCount != (mSvmApMachineCpus - 1))) {
    return 0;
  }

  ApicIds[0] = mSvmApBspApicId;
  Count      = 1;
  for (Cpu = 1; Cpu < mSvmApMachineCpus; Cpu++) {
    if (((mSvmApStagedMask & ((UINTN)1 << Cpu)) == 0) ||
        (SvmApStatus (Cpu) == NULL) || (SvmApStatus (Cpu)->Staged == 0)) {
      return 0;
    }
    ApicIds[Count] = mSvmApApicId[Cpu];
    Count++;
  }
  return Count;
}

/**
  Launch-time invariant.  Called after the CPU-set pin and before VMRUN.

  The guest's visible set is already fixed: the pin enabled exactly the APIC IDs
  SvmApGuestCpuSet() named and disabled every other processor entry.  The
  requirement here is that the set is one this backend actually runs:

    * every visible CPU is either the BSP or a pre-staged AP whose stub is
      installed (SvmApGuestCpuSet() answered for it);
    * the visible count equals 1 + the staged AP count, so a MADT entry the pin
      could not account for can never reach the OS;
    * every staged AP's status record says the staging step reached SVM.

  With the AP path unavailable the set is the BSP alone (the old one-CPU pin),
  which is sound for the same reason: the guest cannot start a CPU it cannot
  see.  The property is "every CPU the guest can run is one this VMM runs",
  never "the guest sees exactly one CPU".
**/
EFI_STATUS
SvmApVerifyLaunchInvariant (
  IN UINT32  GuestVisibleCpus
  )
{
  UINT32  Expected[SVM_MAX_VCPU];
  UINTN   ExpectedCount;
  UINTN   Cpu;

  ExpectedCount = SvmApGuestCpuSet (Expected, SVM_MAX_VCPU);
  if (ExpectedCount == 0) {
    //
    // The AP path is not armed: only the BSP may be visible.
    //
    if (GuestVisibleCpus != 1) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] SVM AP invariant FAILED: the guest would see %u CPUs "
              "but this launch virtualizes the BSP only (the AP park/start path "
              "is not armed) - refusing\n", GuestVisibleCpus));
      return EFI_SECURITY_VIOLATION;
    }
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] SVM AP invariant: launch allowed - guest_visible=1 (BSP "
            "only; the AP park/start path is not armed on this machine)\n"));
    return EFI_SUCCESS;
  }

  if (GuestVisibleCpus != ExpectedCount) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM AP invariant FAILED: the guest would see %u CPUs but "
            "only %lu are pre-staged and startable - refusing the launch\n",
            GuestVisibleCpus, (UINT64)ExpectedCount));
    return EFI_SECURITY_VIOLATION;
  }

  for (Cpu = 1; Cpu < ExpectedCount; Cpu++) {
    if ((mSvmApStagedMask & ((UINTN)1 << Cpu)) == 0) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] SVM AP invariant FAILED: machine CPU%lu was never "
              "pre-staged into SVM - refusing the launch\n", (UINT64)Cpu));
      return EFI_SECURITY_VIOLATION;
    }
    if ((SvmApStatus (Cpu) == NULL) || (SvmApStatus (Cpu)->Staged == 0)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] SVM AP invariant FAILED: CPU%lu has no staged SVM "
              "context - refusing the launch\n", (UINT64)Cpu));
      return EFI_SECURITY_VIOLATION;
    }
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] SVM AP invariant: launch allowed - guest_visible=%u "
          "(BSP APIC %u + %lu pre-staged AP(s)), machine CPUs=%lu, every "
          "visible CPU is one this VMM runs; the park runs after the "
          "firmware's ExitBootServices handshake and each AP's own intercepted "
          "SIPI starts it under SVM\n",
          GuestVisibleCpus, Expected[0], (UINT64)(ExpectedCount - 1),
          (UINT64)mSvmApMachineCpus));
  return EFI_SUCCESS;
}

/**
  TRUE once every AP reached guest HLT with the INIT intercept armed.  Used by
  the evidence line only; the enforcement is the halt in SvmApParkAfterEbs.
**/
BOOLEAN
SvmApAllParked (
  VOID
  )
{
  return mSvmApAllParked;
}
/**
  TRUE when the AMD-V AP park was prepared for exactly this many CPUs.

  Called at S3 arming time: the park itself runs later (at ExitBootServices),
  so this is the proof that every AP was pre-staged and that the low-memory
  stub exists - i.e. that the S3 entry can park and the resume can RE-park,
  rather than discovering at the power cut that an AP was never ours.
**/
BOOLEAN
SvmApIsParkPrepared (
  IN UINTN  NumCpus
  )
{
  if (!mSvmApPrepared) {
    return FALSE;
  }
  if (mSvmApMachineCpus != NumCpus) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM AP: the park was prepared for %lu CPU(s) but the S3 "
            "plan claims %lu - refusing to arm S3 across a CPU-count change\n",
            (UINT64)mSvmApMachineCpus, (UINT64)NumCpus));
    return FALSE;
  }
  if (NumCpus <= 1) {
    return TRUE;
  }
  return (BOOLEAN)((mSvmApStubPa != 0) &&
                   (mSvmApTableCount == (NumCpus - 1)) &&
                   ((mSvmApStagedMask & ~(UINTN)1) != 0));
}

/**
  Invalidate the pre-sleep VV capture and every park fact the resume must not
  trust.

  The VV (the guest's SIPI vector) was learned from the sender's ICR on the
  pre-sleep trampoline.  The guest's own S3 resume code re-runs AP bring-up and
  may rebuild or move that trampoline, and DRAM surviving does not make the
  cached value evidence about the resumed guest.  So the cache and the "all
  parked" fact are cleared here; the wake entry re-parks from scratch and a
  later capture starts clean.  This is also the hook the one-capture design
  names as "invalidate at an S3 resume boundary".

  The VV cascade's scan result is a SECOND cache with exactly the same
  lifetime (SvmAp.c, "the VV resolution cascade"): the page a pre-sleep scan
  found is not evidence about the resumed guest either, and a retained
  "scan already ran" flag would serve it to the first re-parked AP without a
  second scan.  SvmApVvInvalidate() clears both, so it is called here as the
  S3 boundary the cascade's own contract names.  (The two branches that
  introduced the caches were developed independently; this is the one line
  that joins them.)
**/
VOID
SvmApS3InvalidateCache (
  VOID
  )
{
  //
  // The cascade state first: it owns the scan/cache tier.  Then the ICR
  // capture state below, which predates the cascade and is reset separately
  // for the relocated copy.
  //
  SvmApVvInvalidate ("s3-resume");

  mSvmApIcrArmedMask = 0;
  mSvmApIcrDone      = FALSE;
  mSvmApIcrSuccess   = FALSE;
  mSvmApIcrVv        = 0;
  mSvmApIcrReported  = FALSE;
  mSvmApStartReported = 0;
  ZeroMem (mSvmApTraceShown, sizeof (mSvmApTraceShown));
  mSvmApIcrPolls     = 0;
  mSvmApIcrNarrowed  = 0;
  mSvmApIcrArmTsc    = 0;
  mSvmApIcrLastIcrLo = 0;
  mSvmApIcrLastIcrHi = 0;
  mSvmApIcrExitCode  = 0;
  mSvmApIcrExitRip   = 0;

  mSvmApParkedMask = 0;
  mSvmApAllParked  = FALSE;

  //
  // The wake entry runs from the relocated copy, which is where these statics
  // live; publish them anyway so the invalidation is visible to both images
  // (a no-op when the two are the same instance).
  //
  SvmHostSyncScalar (&mSvmApIcrArmedMask, sizeof (mSvmApIcrArmedMask));
  SvmHostSyncScalar (&mSvmApIcrDone, sizeof (mSvmApIcrDone));
  SvmHostSyncScalar (&mSvmApIcrSuccess, sizeof (mSvmApIcrSuccess));
  SvmHostSyncScalar (&mSvmApIcrVv, sizeof (mSvmApIcrVv));
  SvmHostSyncScalar (&mSvmApParkedMask, sizeof (mSvmApParkedMask));
  SvmHostSyncScalar (&mSvmApAllParked, sizeof (mSvmApAllParked));
}
/**
  Publish the park's scalars into the relocated image copy.

  SvmApParkAfterEbs() runs in the ORIGINAL image (the ExitBootServices
  wrapper) while the S3 wake entry runs from the COPY, so the values the
  re-park needs - the stub page its SIPI targets, the APIC-id table, the
  status-page addresses and the staged mask - must be published explicitly.
  SvmApParkAfterEbs already publishes the status-page array and the masks; the
  stub placement, the APIC-id table and the machine CPU count were decided
  before the copy existed and are published here.
**/
VOID
SvmApS3SyncState (
  VOID
  )
{
  SvmHostSyncScalar (&mSvmApPrepared, sizeof (mSvmApPrepared));
  SvmHostSyncScalar (&mSvmApMachineCpus, sizeof (mSvmApMachineCpus));
  SvmHostSyncScalar (&mSvmApStagedMask, sizeof (mSvmApStagedMask));
  SvmHostSyncScalar (&mSvmApParkedMask, sizeof (mSvmApParkedMask));
  SvmHostSyncScalar (&mSvmApAllParked, sizeof (mSvmApAllParked));
  SvmHostSyncScalar (&mSvmApTableCount, sizeof (mSvmApTableCount));
  SvmHostSyncScalar (&mSvmApStubPa, sizeof (mSvmApStubPa));
  SvmHostSyncScalar (&mSvmApCanaryPa, sizeof (mSvmApCanaryPa));
  SvmHostSyncScalar (&mSvmApBspApicId, sizeof (mSvmApBspApicId));
  SvmHostSyncScalar (&mSvmApApicId, sizeof (mSvmApApicId));
  SvmHostSyncScalar (&mSvmApStatusPa, sizeof (mSvmApStatusPa));
  SvmHostSyncScalar (&gSvmVcpu[0], sizeof (gSvmVcpu));
}


/**
  Re-run the AP park after the S3 reset.

  WHY THIS MUST EXIST: the park's only trigger is the driver's
  ExitBootServices wrapper, and that wrapper does not run again on an S3
  resume.  The reset put every AP back in "halted until SIPI", with SVM off and
  its EFER cleared, while the in-RAM state still says "parked".  So the wake
  entry calls this BEFORE it VMRUNs the guest: the same INIT-SIPI-SIPI to the
  same low-memory park stub the EBS park used, with the same status-page
  handshake and the same fail-closed rule (an AP that does not re-park stops
  the resume; a natively running AP must never race OS code).

  The park stub, its parameter table and the per-AP VMCB/HSAVE/status pages
  all live in reserved RAM and survived the sleep, which is why the stub is
  re-entered rather than rebuilt.

  @retval TRUE  every AP was parked again.
  @retval FALSE a park failed; the caller must fail closed.
**/
BOOLEAN
SvmApS3Repark (
  VOID
  )
{
  UINTN                Cpu;
  UINTN                Parked = 0;
  UINTN                Failed = 0;
  SVM_AP_PARK_STATUS  *Status;


  EFI_STATUS           IpiStatus;
  UINT8                StubVector;
  UINT64               ApicBase;

  if (!mSvmApPrepared || (mSvmApMachineCpus <= 1)) {
    SvmApSerial ("[AP-S3-NONE]");
    return TRUE;
  }

  StubVector = (UINT8)(mSvmApStubPa >> 12);

  //
  // The S3 reset cleared the LAPIC's software-enable bit; INIT/SIPI delivery
  // through the ICR still needs it.  Same first step as the VT-x resume park.
  //
  ApicBase = ApicGetBaseMsr () & ~(UINT64)0xFFF;
  if (ApicBase != 0) {
    MmioOr32 ((UINTN)ApicBase + 0x0F0, 0x100);   // LAPIC SVR: APIC_ENABLE
  }

  SvmApSerial ("[AP-S3-REPARK]");

  for (Cpu = 1; Cpu < mSvmApMachineCpus; Cpu++) {
    Status = SvmApStatus (Cpu);
    if ((Status == NULL) || ((mSvmApStagedMask & ((UINTN)1 << Cpu)) == 0)) {
      Failed++;
      continue;
    }

    //
    // A fresh status page for a fresh park.  The AP's own stub rewrites it.
    // The NMI doorbell is enabled only when its host gate survived the reset
    // installation (SvmS3.c reinstalls it before this call): with it, an AP
    // whose INIT arrives after the resume can make this CPU take the exit that
    // runs the scan/capture resolution, because the VV cache was invalidated
    // with the sleep.  Without it the AP can only use a VV that is already
    // stamped, and it fails closed otherwise.
    //
    ZeroMem (Status, sizeof (*Status));
    Status->ApicId         = mSvmApApicId[Cpu];
    Status->BspApicId      = mSvmApBspApicId;
    Status->DoorbellEnable =
      (BOOLEAN)(mSvmApDoorbellCapable && SvmHostNmiGateReady ()) ? 1u : 0u;
    //
    // The pre-staging (SvmApStageEntry, at driver entry) is what "Staged"
    // records, and it survives the sleep in RAM.  Zeroing the status page for
    // the re-park must not erase it: the launch invariant re-checks every AP's
    // Staged bit after this function returns, and that check is what refuses a
    // resume on a half-staged CPU.
    //
    Status->Staged       = 1;
    Status->StageStatus  = EFI_SUCCESS;

    //
    // Rebuild the AP's park VMCB - the same builder the cold-boot park used,
    // not a field patch.
    //
    // Two different states can be in that page across the sleep:
    //   * the second-entry cold-boot park (VMMCALL cleared, RIP=3, the guest
    //     halted in its `hlt`), or
    //   * the OS-start state, when the OS had brought this AP up before the
    //     suspend (SvmApBuildStartVmcb: CS.base = VV<<12, the INIT intercept
    //     armed, no VMMCALL intercept).
    // Re-entering either as-is does not run the stub's handshake: the first
    // parked AP went straight to `hlt` and never exited (measured as
    // [AP-S3-TIMEOUT] with every status field zero), and a started AP's VMCB
    // would execute its stale trampoline.  After the reset the AP is parked
    // from scratch, so its VMCB is the cold-boot park VMCB again.
    //
    gSvmVcpu[Cpu].ApGuestActive     = FALSE;
    gSvmVcpu[Cpu].ApReparkRequested = FALSE;
    gSvmVcpu[Cpu].HltResumable      = FALSE;
    gSvmVcpu[Cpu].ApStarts          = 0;
    SvmApBuildParkVmcb (Cpu);
    if (gSvmVcpu[Cpu].Published.VmcbPhysical == 0) {
      Failed++;
      continue;
    }

    IpiStatus = ApicSendInitIpi (mSvmApApicId[Cpu]);
    if (EFI_ERROR (IpiStatus)) {
      Failed++;
      continue;
    }
    SvmApWaitMs (10);

    IpiStatus = ApicSendSipi (mSvmApApicId[Cpu], StubVector);
    if (!EFI_ERROR (IpiStatus)) {
      SvmApWaitMs (1);
      IpiStatus = ApicSendSipi (mSvmApApicId[Cpu], StubVector);
    }
    if (EFI_ERROR (IpiStatus)) {
      Failed++;
      continue;
    }

    if (!SvmApWaitForValue (&Status->Parked, 1, 1000)) {
      SvmApSerial ("[AP-S3-TIMEOUT]");
      //
      // Name how far the AP's stub got.  The stub records the APIC id the
      // moment it finds its table entry (and before any MSR write), then
      // Entered/VmrunCount around the first VMRUN, then Parked.  A timeout with
      // ApicId set proves the SIPI started it and the table lookup matched; a
      // zero ApicId means it never reached the stub's 32-bit stage.
      //
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3-SVM: AP%lu status: apicId=%u entered=%u vmrun=%u "
              "parked=%u exit=0x%lx initSeen=%u eferSvme=0x%x startCs=0x%x "
              "startTimeout=%u canary=0x%x\n",
              (UINT64)Cpu, Status->ApicId, Status->Entered, Status->VmrunCount,
              Status->Parked, (UINT64)Status->ExitCode, Status->InitSeen,
              Status->EferSvme, Status->StartCsBase, Status->StartTimeout,
              (UINT32)(*(volatile UINT16 *)(UINTN)
                         (mSvmApCanaryPa + SVM_AP_PARK_OFF_CANARY_COUNTER))));
      Failed++;
      continue;
    }
    mSvmApParkedMask |= ((UINTN)1 << Cpu);
    SvmApSerial ("[AP-S3-OK]");
    Parked++;
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3-SVM: AP re-park: %lu/%lu AP(s) back under SVM after the "
          "reset (%lu failure(s))\n",
          (UINT64)Parked, (UINT64)(mSvmApMachineCpus - 1), (UINT64)Failed));

  if (Failed != 0) {
    SvmApSerial ("[AP-S3-FAIL]");
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3-SVM: %lu AP(s) did NOT re-park - refusing to resume "
            "(an AP outside SVM would run OS code natively)\n",
            (UINT64)Failed));
    return FALSE;
  }

  mSvmApAllParked = TRUE;
  SvmApSerial ("[AP-S3-PARKED]");
  return TRUE;
}


// ===========================================================================
// THE OS-STARTED AP: the parked AP's handler hands the CPU to this VMM's own
// 64-bit host loop, and the AP runs the OS's SIPI trampoline as a guest.
//
// This is the half Phase A did not have.  Until now an intercepted STARTUP had
// nowhere to go: the stub could VMRUN the AP at VV << 12 once, but the started
// guest's first intercept ended the run and the AP was gone.  A real OS AP
// executes kernel code forever, so the AP needs what the BSP has - a persistent
// VMRUN loop whose #VMEXITs go through SvmExitDispatch() - and on SVM that loop
// cannot be named in a control structure the way VT-x names HOST_RIP/HOST_RSP.
// The stub therefore *constructs* the host context: identity CR3, PAE + LME +
// paging, the 64-bit GDT, and this CPU's host stack, then calls SvmApGuestEntry.
//
// From there the AP's state machine is the BSP's, not a second one:
//   PARKED   the guest HLTs inside its VMCB with the INIT intercept armed
//   INIT     #VMEXIT(INIT 0x63): the stub publishes InitSeen and enters here
//   STARTED  VMCB = the architectural SIPI reset state at VV << 12; the
//            pending INIT is disposed of as README's R_INIT -> #SX -> IVT[30]
//            (which *is* VV:0000), and AsmSvmRunLoop() dispatches every exit
//   REPARK   a later INIT while running: the dispatcher sets ApReparkRequested
//            and ends the run; this loop waits for the (next) VV and starts
//            again at it - the OS can bring the same AP up twice
//
// What the AP's guest starts with is the architecture's SIPI state, not an
// invention: CS.selector = VV<<8 (CS.base = VV<<12), DS/ES/SS/FS/GS base 0 with
// limit 0xFFFF, CR0 = 0x60000010 (ET|CD|NW, PE=0), CR3=CR4=0, EFER=0 (SVME is
// hypervisor state), RFLAGS=2, RIP=0, RSP=0xFFFE, GDTR/IDTR base 0 with limit
// 0xFFFF.  The VM86 construction VT-x needs (hw/guest/Sipi.c) exists because a
// UG-less VMCS cannot enter PE=0; a VMCB can, so on AMD the AP runs the real
// trampoline instead of an interpreter.
// ===========================================================================

//
// The stub's 64-bit entry hands one parameter entry to SvmApGuestEntry().  The
// bound on an unresolved VV is measured in doorbell rings, not wall time: this
// code runs on an AP whose own clock is the only one it can trust, and each
// ring makes the sender take exactly one exit.
//
#define SVM_AP_VV_MAX_RINGS  4096u
#define SVM_AP_VV_RING_SPIN  40000u

/**
  Fill one segment record for the SIPI reset state (16-bit, page-limited base).
**/
STATIC
VOID
SvmApFillSipiSegment (
  OUT SVM_SEGMENT  *Segment,
  IN  UINT16        Selector,
  IN  UINT64        Base,
  IN  UINT16        Attributes
  )
{
  Segment->Selector = Selector;
  Segment->Base     = Base;
  Segment->Limit    = 0xFFFFu;
  Segment->Attrib   = Attributes;
}

/**
  Ring the sender's NMI doorbell from this AP.

  The AP is in host mode with GIF=0 after #VMEXIT(INIT); GIF gates *taking*
  events, not sending them, so the ICR write below is a plain xAPIC store.  The
  status flag is written (with a fence) before the ring so the sender can tell
  this doorbell from a real NMI.

  The LAPIC's software-enable bit is set first: the firmware enabled it, but the
  AP's own APIC state across an INIT/park must not be assumed.
**/
STATIC
VOID
SvmApRingDoorbell (
  IN OUT SVM_AP_PARK_STATUS  *Status
  )
{
  UINT32  Destination;

  if (Status == NULL) {
    return;
  }
  *(volatile UINT32 *)(UINTN)0xFEE000F0 = 0x000001FFu;  // SVR: enabled, spurious 0xFF
  *(volatile UINT32 *)(UINTN)0xFEE00080 = 0x00000000u;  // TPR
  Status->DoorbellSeq++;
  MemoryFence ();
  Destination = (Status->BspApicId & 0xFFu) << 24;
  *(volatile UINT32 *)(UINTN)0xFEE00310 = Destination;      // ICR hi
  *(volatile UINT32 *)(UINTN)0xFEE00300 = 0x00000400u;      // ICR lo: NMI
}

/**
  Wait, bounded, until the sender's VMM publishes this AP's SIPI vector.

  Every ring is one exit on the sender: the sender's dispatch reads the
  sender's ICR (or resolves VV from the scan/cache tier) and publishes.  A VV
  already stamped into the status page - the boot's earlier resolution - is
  taken immediately, which is the normal case for a second bring-up of the same
  AP: no ring, no capture, no sender exit.

  @retval TRUE   Status->Vv is the vector to start at.
  @retval FALSE  The bound expired; the caller must leave the AP parked.
**/
STATIC
BOOLEAN
SvmApWaitForVv (
  IN OUT SVM_AP_PARK_STATUS  *Status
  )
{
  UINT32  Ring;
  UINTN   Spin;

  if (Status == NULL) {
    return FALSE;
  }

  for (Ring = 0; Ring < SVM_AP_VV_MAX_RINGS; Ring++) {
    if ((Status->VvValid != 0) && (Status->Vv != 0) && (Status->Vv <= 0xFFu)) {
      return TRUE;
    }
    if ((Status->DoorbellEnable == 0)) {
      //
      // No way to ask the sender for an exit: only a VV the sender (or the
      // boot's earlier resolution) already stamped can start this AP.  Spinning
      // for the full ring budget would just delay the fail-closed halt.
      //
      for (Spin = 0; Spin < SVM_AP_VV_RING_SPIN; Spin++) {
        CpuPause ();
      }
      return (BOOLEAN)((Status->VvValid != 0) && (Status->Vv != 0) &&
                       (Status->Vv <= 0xFFu));
    }
    SvmApRingDoorbell (Status);
    for (Spin = 0; Spin < SVM_AP_VV_RING_SPIN; Spin++) {
      CpuPause ();
      if ((Status->VvValid != 0) && (Status->Vv != 0) &&
          (Status->Vv <= 0xFFu)) {
        return TRUE;
      }
    }
  }
  return (BOOLEAN)((Status->VvValid != 0) && (Status->Vv != 0) &&
                   (Status->Vv <= 0xFFu));
}

/**
  Build this AP's VMCB for one OS start at the SIPI vector.

  The guest state is the architectural INIT/SIPI reset state (see the section
  comment).  The intercept set is the BSP's OS-facing set - I/O, MSR, CPUID,
  HLT, SHUTDOWN and #UD - plus INIT, which is what re-parks the AP when the OS
  resets it.  No CR intercepts: the guest's page tables and CRs are its own, the
  host's are in the HSAVE page.

  The pending INIT (the #VMEXIT that got us here) is disposed of by the
  architecture's own INIT redirect: with VM_CR.R_INIT set the INIT becomes a
  guest #SX (vector 30) instead of a core reset, and IVT[30] is written as
  VV:0000 - so the very first thing the started guest executes is a jump to
  the SIPI vector, exactly where a real STARTUP would have put it.  That is why
  the VMCB IDTR points at the status page and why the IVT entry is written
  there: taking the INIT for real would clear EFER.SVME and reset the core
  (APM Vol. 2 Table 14-1, section 15.13.4).
**/
STATIC
VOID
SvmApBuildStartVmcb (
  IN UINTN   CpuIndex,
  IN UINT32  Vv
  )
{
  SVM_VCPU  *Vcpu;
  SVM_VMCB  *Vmcb;
  UINT64     Vmcr;

  if ((CpuIndex >= SVM_MAX_VCPU) || (Vv == 0) || (Vv > 0xFFu)) {
    return;
  }
  Vcpu = &gSvmVcpu[CpuIndex];
  Vmcb = Vcpu->Vmcb;
  if (Vmcb == NULL) {
    return;
  }

  ZeroMem (Vmcb, SVM_VMCB_SIZE);

  //
  // The INIT intercept is deliberately CLEAR on the entry that consumes the
  // pending INIT: with it set, VMRUN would immediately #VMEXIT(INIT) again
  // instead of letting VM_CR.R_INIT turn the INIT into the guest's #SX into
  // IVT[30] - an endless re-park.  The first exit after the start arms it (the
  // AP branch in SvmExitDispatch), so a later INIT is intercepted again.
  //
  Vmcb->Control.Intercept           = SVM_INTERCEPT_IO |
                                      SVM_INTERCEPT_MSR |
                                      SVM_INTERCEPT_CPUID |
                                      SVM_INTERCEPT_HLT |
                                      SVM_INTERCEPT_SHUTDOWN;
  Vmcb->Control.InterceptExceptions = BIT6;         // vector 6 = #UD -> emulator
  Vmcb->Control.IopmBasePa          = Vcpu->Published.IopmPhysical;
  Vmcb->Control.MsrpmBasePa         = Vcpu->Published.MsrpmPhysical;
  Vmcb->Control.GuestAsid           = (UINT32)CpuIndex + 1;
  Vmcb->Control.TlbControl          = 1;
  Vmcb->Control.IntCtl              = SvmReadTpr ();
  Vmcb->Control.ExitCode            = SVM_EXIT_INVALID;

  SvmApFillSipiSegment (&Vmcb->Save.Cs, (UINT16)(Vv << 8),
                        (UINT64)Vv << 12, 0x009B);
  SvmApFillSipiSegment (&Vmcb->Save.Ds, 0, 0, 0x0093);
  SvmApFillSipiSegment (&Vmcb->Save.Es, 0, 0, 0x0093);
  SvmApFillSipiSegment (&Vmcb->Save.Ss, 0, 0, 0x0093);
  SvmApFillSipiSegment (&Vmcb->Save.Fs, 0, 0, 0x0093);
  SvmApFillSipiSegment (&Vmcb->Save.Gs, 0, 0, 0x0093);

  Vmcb->Save.Gdtr.Base  = 0;
  Vmcb->Save.Gdtr.Limit = 0xFFFFu;
  //
  // The real-mode IVT is located through the IDTR (Intel SDM Vol. 3 6.10.1),
  // so the redirect's #SX reads IVT[30] from the status page.  IVT[30] itself
  // is VV:0000, written below.
  //
  Vmcb->Save.Idtr.Base  = Vcpu->Published.DataPhysical;
  Vmcb->Save.Idtr.Limit = 0x3FFu;
  *(UINT32 *)(Vcpu->Data + 30 * 4) = (UINT32)Vv << 24;   // 0x78: offset 0, seg Vv<<8

  Vmcb->Save.Ldtr.Base  = 0;
  Vmcb->Save.Ldtr.Limit = 0;
  //
  // TR: VMRUN requires a valid busy TSS record.  This guest never uses it (it
  // runs in real mode and then on its own tables), so a zeroed 0x68-byte image
  // in the per-CPU spare page is enough and is never the firmware's TSS.
  //
  Vmcb->Save.Tr.Selector = 0;
  Vmcb->Save.Tr.Base     = Vcpu->BlockPhysical + SVM_VCPU_SPARE_PAGE *
                           EFI_PAGE_SIZE;
  Vmcb->Save.Tr.Limit    = 0x0067u;
  Vmcb->Save.Tr.Attrib   = 0x008Bu;

  Vmcb->Save.Cpl    = 0;
  Vmcb->Save.Cr0    = 0x60000010u;   // ET|CD|NW: PE=0, PG=0 (the INIT state)
  Vmcb->Save.Cr3    = 0;
  Vmcb->Save.Cr4    = 0;
  Vmcb->Save.Efer   = SVM_EFER_SVME;
  Vmcb->Save.Pat    = 0x0007040600070406u;  // the architectural reset value
  Vmcb->Save.Rflags = 0x00000002u;   // IF=0, VM=0
  Vmcb->Save.Rip    = 0;
  Vmcb->Save.Rsp    = 0xFFFEu;
  Vmcb->Save.Rax    = 0;
  Vmcb->Save.Dr6    = 0xFFFF0FF0u;
  Vmcb->Save.Dr7    = 0x00000400u;

  //
  // The guest's software view of the CRs/MSRs the intercepts answer from: the
  // same seeding the BSP's launch uses, so an AP's RDMSR/RDCR is answered from
  // the state its own VMCB describes.
  //
  SvmVcpuViewsFromVmcb (Vcpu);

  //
  // The INIT redirect: from here a pending INIT is a guest #SX, not a reset.
  //
  Vmcr = AsmReadMsr64 (SVM_MSR_VM_CR);
  if ((Vmcr & BIT1) == 0) {
    AsmWriteMsr64 (SVM_MSR_VM_CR, Vmcr | BIT1);
  }

  Vcpu->HltResumable     = TRUE;
  Vcpu->ApGuestActive    = TRUE;
  Vcpu->ApReparkRequested = FALSE;
  MemoryFence ();
}

/**
  The 64-bit AP host loop.  Entered by the low-memory stub's long-mode block
  (SvmApPark.nasm, SVM_AP_PARK_OFF_HOST64) after the AP's first intercepted
  INIT, with the identity CR3 installed and RSP on this CPU's host stack.

  @param[in] EntryPa  Physical address of this AP's SVM_AP_PARK_ENTRY.
**/
VOID
EFIAPI
SvmApGuestEntry (
  IN UINT32  EntryPa
  )
{
  SVM_AP_PARK_ENTRY   *Entry;
  SVM_AP_PARK_STATUS  *Status;
  SVM_VCPU            *Vcpu;
  SVM_VMCB            *Vmcb;
  UINTN                CpuIndex;
  UINTN                Result;
  UINT32               Starts;

  Entry = (SVM_AP_PARK_ENTRY *)(UINTN)EntryPa;
  if (Entry->EntryPa != EntryPa) {
    SvmApSerialHost ("\r\n[AP-RUN-BAD-ENTRY]\r\n");
    CpuDeadLoop ();
  }

  //
  // Identify the CPU from the entry's own physical address: every table slot is
  // 32 bytes and the table starts at a known offset in the reserved page.  The
  // APIC ID alone is not proof (it is guest-visible), the address is.
  //
  {
    UINT32  Off;
    UINT32  Index;

    Off = EntryPa - (EntryPa & ~(UINT32)(EFI_PAGE_SIZE - 1));
    if ((Off < SVM_AP_PARK_OFF_TABLE) ||
        (Off >= (SVM_AP_PARK_OFF_TABLE +
                 SVM_AP_TABLE_MAX * sizeof (SVM_AP_PARK_ENTRY))) ||
        (((Off - SVM_AP_PARK_OFF_TABLE) %
          sizeof (SVM_AP_PARK_ENTRY)) != 0)) {
      SvmApSerialHost ("\r\n[AP-RUN-BAD-ENTRY]\r\n");
      CpuDeadLoop ();
      return;
    }
    Index = (Off - SVM_AP_PARK_OFF_TABLE) /
            sizeof (SVM_AP_PARK_ENTRY);
    CpuIndex = (UINTN)Index + 1;

    SvmApSerialHost ("\r\n[AP-RUN]");
    SvmApSerialHexHost (" cpu=", (UINT32)CpuIndex);
    SvmApSerialHexHost (" entry=", EntryPa);
    SvmApSerialHost ("\r\n");
  }
  if ((CpuIndex >= SVM_MAX_VCPU) || (CpuIndex >= mSvmApMachineCpus)) {
    SvmApSerialHost ("\r\n[AP-RUN-BAD-CPU]\r\n");
    CpuDeadLoop ();
    return;
  }

  Vcpu   = &gSvmVcpu[CpuIndex];
  Vmcb   = Vcpu->Vmcb;
  Status = SvmApStatus (CpuIndex);
  if ((Vmcb == NULL) || (Status == NULL)) {
    SvmApSerialHost ("\r\n[AP-RUN-NO-VMCB]\r\n");
    CpuDeadLoop ();
    return;
  }

  //
  // The paging provider is per-CPU (Emulator.c keys it by this CPU's APIC ID),
  // so the AP's emulated instructions are fetched through the AP's own guest
  // page tables, exactly like the BSP's.
  //
  for (;;) {
    if (!SvmApWaitForVv (Status)) {
      Status->StartTimeout = 1;
      SvmApSerialHost ("[AP-NO-VV]");
      SvmApSerialHexHost (" cpu=", (UINT32)CpuIndex);
      SvmApSerialHost ("\r\n");
      CpuDeadLoop ();
      return;
    }

    SvmApBuildStartVmcb (CpuIndex, Status->Vv);

    //
    // Prove the vector before entering it.  The scan/capture answer is a
    // physical vector; if the page there is empty (all zero or all 0xFF) the
    // answer is stale - a firmware blob that has since been overwritten, or a
    // capture of a trampoline the guest has already moved - and starting a
    // guest there executes arbitrary memory.  Refuse by name instead, keeping
    // the AP parked; the OS then sees one fewer CPU, which is the fail-closed
    // direction.  The bytes are also recorded, so a refusal names what it saw.
    //
    {
      UINT8   *VectorPage;
      UINTN    Index;
      BOOLEAN  Blank;

      VectorPage = (UINT8 *)(UINTN)((UINT32)Status->Vv << 12);
      Blank = TRUE;
      for (Index = 0; Index < 16; Index++) {
        if ((VectorPage[Index] != 0x00) && (VectorPage[Index] != 0xFF)) {
          Blank = FALSE;
          break;
        }
      }
      SvmApSerialHost ("[AP-VECTOR]");
      SvmApSerialHexHost (" vv=", Status->Vv);
      for (Index = 0; Index < 8; Index++) {
        SvmApSerialHexHost (" ", VectorPage[Index]);
      }
      SvmApSerialHost ("\r\n");
      if (Blank) {
        Status->StartTimeout = 2;      // the vector names empty memory
        SvmApSerialHost ("[AP-NO-CODE]\r\n");
        CpuDeadLoop ();
        return;
      }
    }

    Starts = Status->ApStarts + 1;
    Status->ApStarts    = Starts;
    Status->Starting    = 1;
    Status->StartRip    = 0;
    Status->StartRax    = 0;
    Status->StartCsBase = Status->Vv << 12;
    SvmApSerialHost ("\r\n[AP-START]");
    SvmApSerialHexHost (" cpu=", (UINT32)CpuIndex);
    SvmApSerialHexHost (" vv=", Status->Vv);
    SvmApSerialHexHost (" csbase=", Status->StartCsBase);
    SvmApSerialHexHost (" icr_reads=", mSvmApVvIcrReads);
    SvmApSerialHexHost (" nmi=", mSvmApNmiExits);
    SvmApSerialHost ("\r\n");

    SvmPagingStateProviderOn (Vcpu);
    Result = AsmSvmRunLoop (Vcpu->Published.VmcbPhysical,
                            (VOID *)(UINTN)Vmcb,
                            (VOID *)&gGuest[CpuIndex],
                            CpuIndex);
    SvmPagingStateProviderOff ();

    Status->Starting      = 2;
    Status->StartExitCode = (UINT32)Vmcb->Control.ExitCode;
    Status->StartRip      = (UINT32)Vmcb->Save.Rip;
    Status->StartRax      = (UINT32)Vmcb->Save.Rax;
    Status->StartCsBase   = (UINT32)Vmcb->Save.Cs.Base;

    if (!Vcpu->ApReparkRequested) {
      //
      // The dispatcher stopped for a reason that is not "the OS reset me":
      // an exit it cannot handle.  Leave the AP halted in the host, with the
      // run's last exit recorded, rather than resuming something unknown.
      //
      SvmApSerialHost ("[AP-STOP]");
      SvmApSerialHexHost (" cpu=", (UINT32)CpuIndex);
      SvmApSerialHexHost (" exit=", Status->StartExitCode);
      SvmApSerialHexHost (" rip=", Status->StartRip);
      SvmApSerialHexHost (" starts=", Starts);
      SvmApSerialHost ("\r\n");
      CpuDeadLoop ();
    }

    //
    // The OS reset this AP while it was running.  The INIT is still pending
    // and GIF is 0; the next VMRUN (with the redirect armed) turns it into the
    // guest's #SX into IVT[30] = (the next) VV:0000.  Wait for the vector the
    // same way the first start did - in this boot that is normally already
    // stamped, so no doorbell is needed.
    //
    Vcpu->ApReparkRequested = FALSE;
    SvmApSerialHost ("[AP-REPARK]");
    SvmApSerialHexHost (" cpu=", (UINT32)CpuIndex);
    SvmApSerialHexHost (" dispatcher=", (UINT32)Result);
    SvmApSerialHost ("\r\n");
  }
}

// ===========================================================================
// Phase B: the ICR capture - PAUSE/RDTSC armed between the AP's INIT and the
// first STARTUP sample, VV published to the parked AP, the AP started at
// VV << 12 through VM_CR.R_INIT -> #SX -> IVT[30].
// ===========================================================================

/**
  Write one fixed string and one hex value to COM2 without DebugLib.

  The exit path runs after ExitBootServices, from the relocated copy; the
  firmware's DEBUG/serial stack is not a safe dependency there (the AP park
  evidence made the same choice).  COM2 I/O from host mode reaches the real
  16550 directly.
**/
STATIC
CHAR8 *
SvmApHex32 (
  IN OUT CHAR8  *Cursor,
  IN     UINT32  Value
  )
{
  STATIC CONST CHAR8  Hex[] = "0123456789ABCDEF";
  INTN                Shift;

  *Cursor++ = '0';
  *Cursor++ = 'x';
  for (Shift = 28; Shift >= 0; Shift -= 4) {
    *Cursor++ = Hex[(Value >> Shift) & 0xF];
  }
  return Cursor;
}

VOID
SvmApSerialHex (
  IN CONST CHAR8  *Label,
  IN UINT32        Value
  )
{
  CHAR8  Line[48];
  CHAR8  *Cursor;

  Cursor = Line;
  while ((*Label != '\0') && (Cursor < &Line[sizeof (Line) - 12])) {
    *Cursor++ = *Label++;
  }
  Cursor = SvmApHex32 (Cursor, Value);
  *Cursor++ = '\r';
  *Cursor++ = '\n';
  *Cursor = '\0';
  SvmApSerial (Line);
}

//
// Per-CPU line assembly for the host-mode COM2 writers, plus the COM2 UART
// lock they share.  Measured on the 3-vCPU two-model arm (run 49076427785):
// the BSP's exit handler prints "[AP-VV] source=Cache ..." and "[AP-VV-DB]
// keep ..." while an AP's own exit handler prints its [AP-START]/[AP-VECTOR]
// lines, and because the per-field writers below poll THRE only per field,
// the characters of two CPUs' lines interleave on the shared UART and neither
// line is legible.  The fix is line-atomics: every host-mode fragment is
// appended to the CALLING CPU's own pending-line buffer, and a completed line
// (up to and including its '\n') is emitted in one go under the UART lock, so
// no other CPU's characters can land inside it.  The buffers are per CPU, so
// appending never needs the lock; the lock is held only across the UART write
// of one whole line.  Pre-EBS callers run on the BSP alone and index buffer 0.
//
STATIC UINT32  mSvmApUartLock;
STATIC CHAR8   mSvmApLineBuf[SVM_MAX_VCPU][192];
STATIC UINTN   mSvmApLineLen[SVM_MAX_VCPU];

/**
  Emit one assembled line to COM2 atomically and reset the buffer.  The longest
  line this file prints is "[AP-VECTOR] vv=0x........" plus eight byte fields
  (~140 chars); 192 leaves headroom.  A fragment longer than the buffer is a
  defect in the caller, not here: the partial line is flushed so nothing is
  dropped and the remainder starts a new (split) line.
**/
STATIC
VOID
SvmApUartFlushLine (
  IN UINTN  Cpu
  )
{
  UINTN  Spin;

  if (mSvmApLineLen[Cpu] == 0) {
    return;
  }
  while (InterlockedCompareExchange32 (&mSvmApUartLock, 0, 1) != 0) {
    CpuPause ();
  }
  for (Spin = 0; Spin < mSvmApLineLen[Cpu]; Spin++) {
    while ((IoRead8 (0x2FD) & 0x20u) == 0) {   // LSR.THRE
      CpuPause ();
    }
    IoWrite8 (0x2F8, (UINT8)mSvmApLineBuf[Cpu][Spin]);
  }
  InterlockedCompareExchange32 (&mSvmApUartLock, 1, 0);
  mSvmApLineLen[Cpu] = 0;
}

/**
  Write one string to COM2 from HOST mode, line-atomically (see the buffer
  comment above).

  The raw writer above deliberately does not wait: in the launch guest a
  readiness poll is one I/O #VMEXIT per byte, and the park path was measured to
  stall when it did that.  In host mode - the AP path and every exit handler - a
  poll is a direct port read, and a 40-character line does not fit the UART's
  16-byte FIFO: measured on the 2-CPU arm, an AP's `[AP-START]` line arrived as
  `[AP-RUN] cp u` because the BSP was writing COM2 at the same time.  The host
  writer waits, and since run 49076427785 it also assembles each line before
  emitting it under the UART lock, so two CPUs' lines stay whole.
**/
VOID
SvmApSerialHost (
  IN CONST CHAR8  *Text
  )
{
  UINTN  Cpu;
  UINTN  Index;

  Cpu = VmxGetCurrentCpuIndex ();
  if (Cpu >= SVM_MAX_VCPU) {
    Cpu = 0;                    // out-of-range sentinel: the BSP owns buffer 0
  }
  for (Index = 0; Text[Index] != '\0'; Index++) {
    if (mSvmApLineLen[Cpu] >= (sizeof (mSvmApLineBuf[0]) - 1)) {
      SvmApUartFlushLine (Cpu);   // degenerate: caller's line exceeded the buffer
    }
    mSvmApLineBuf[Cpu][mSvmApLineLen[Cpu]++] = Text[Index];
    if (Text[Index] == '\n') {
      SvmApUartFlushLine (Cpu);
    }
  }
}

/**
  SvmApSerialHex's host-mode twin (same line format, different writer).
**/
VOID
SvmApSerialHexHost (
  IN CONST CHAR8  *Label,
  IN UINT32        Value
  )
{
  CHAR8  Line[48];
  CHAR8  *Cursor;

  Cursor = Line;
  while ((*Label != '\0') && (Cursor < &Line[sizeof (Line) - 12])) {
    *Cursor++ = *Label++;
  }
  Cursor = SvmApHex32 (Cursor, Value);
  *Cursor++ = '\r';
  *Cursor++ = '\n';
  *Cursor = '\0';
  SvmApSerialHost (Line);
}

/**
  Return the status record of a parked AP whose INIT is pending and whose stub
  has not started yet, or NULL.

  The exit path cannot use SvmApStatus() (that is gSvmVcpu[Cpu].Data in the
  *original* image; this code runs from the copy).  It uses the physical pages
  synced by SvmApParkAfterEbs instead.
**/
STATIC
SVM_AP_PARK_STATUS *
SvmApIcrFindAp (
  IN UINT32  ApicId
  )
{
  UINTN                Cpu;
  SVM_AP_PARK_STATUS   *Status;

  if ((mSvmApMachineCpus <= 1) || (mSvmApMachineCpus > SVM_MAX_VCPU)) {
    return NULL;
  }
  for (Cpu = 1; Cpu < mSvmApMachineCpus; Cpu++) {
    if (mSvmApStatusPa[Cpu] == 0) {
      continue;
    }
    Status = (SVM_AP_PARK_STATUS *)(UINTN)mSvmApStatusPa[Cpu];
    if ((Status->ApicId == ApicId) &&
        (Status->InitSeen == 1) &&
        (Status->Starting == 0) &&
        (Status->StartExitCode == 0) &&
        (Status->StartTimeout == 0)) {
      return Status;
    }
  }
  return NULL;
}

STATIC
SVM_AP_PARK_STATUS *
SvmApIcrFirstPending (
  VOID
  )
{
  UINTN                Cpu;
  SVM_AP_PARK_STATUS   *Status;

  if ((mSvmApMachineCpus <= 1) || (mSvmApMachineCpus > SVM_MAX_VCPU)) {
    return NULL;
  }
  for (Cpu = 1; Cpu < mSvmApMachineCpus; Cpu++) {
    if (mSvmApStatusPa[Cpu] == 0) {
      continue;
    }
    Status = (SVM_AP_PARK_STATUS *)(UINTN)mSvmApStatusPa[Cpu];
    if ((Status->InitSeen == 1) &&
        (Status->Starting == 0) &&
        (Status->StartExitCode == 0) &&
        (Status->StartTimeout == 0)) {
      return Status;
    }
  }
  return NULL;
}

/**
  One-word names for the VV markers.  A log line that says `source=Scan`,
  `source=Cache` or `source=Icr` names the tier that answered.
**/
STATIC
CONST CHAR8 *
SvmApVvSourceName (
  IN UINT32  Source
  )
{
  switch (Source) {
    case SVM_AP_VV_SRC_SCAN:  return "Scan";
    case SVM_AP_VV_SRC_ICR:   return "Icr";
    case SVM_AP_VV_SRC_CACHE: return "Cache";
    default:                  return "None";
  }
}

STATIC
CONST CHAR8 *
SvmApVvOsName (
  IN UINT32  Os
  )
{
  switch (Os) {
    case SVM_AP_VV_OS_WINDOWS: return "windows";
    case SVM_AP_VV_OS_LINUX:   return "linux";
    default:                   return "none";
  }
}

/**
  Write "label=0x........" to COM2 without the trailing CRLF `SvmApSerialHex`
  adds, so several fields can share one marker line.  Runs in host mode, where
  the port write is direct.
**/
STATIC
VOID
SvmApSerialField (
  IN CONST CHAR8  *Label,
  IN UINT32        Value
  )
{
  CHAR8  Line[48];
  CHAR8  *Cursor;

  Cursor = Line;
  while ((*Label != '\0') && (Cursor < &Line[sizeof (Line) - 12])) {
    *Cursor++ = *Label++;
  }
  Cursor = SvmApHex32 (Cursor, Value);
  *Cursor = '\0';
  SvmApSerialHost (Line);
}

//
// Physical-memory reads for the scan.  Byte-sized loads assembled by hand: the
// fields are unaligned by design (+0x0E, +0x60, +0x66, +0x6A) and a byte
// helper cannot be miscompiled into an aligned access.  This runs in host mode
// with the driver's identity mapping, so a low "physical address" is simply
// that address.
//
STATIC
UINT8
SvmApPeek8 (
  IN UINT64  Pa
  )
{
  return *(volatile UINT8 *)(UINTN)Pa;
}

STATIC
UINT16
SvmApPeek16 (
  IN UINT64  Pa
  )
{
  return (UINT16)((UINT16)SvmApPeek8 (Pa) |
                  ((UINT16)SvmApPeek8 (Pa + 1) << 8));
}

STATIC
UINT32
SvmApPeek32 (
  IN UINT64  Pa
  )
{
  return (UINT32)SvmApPeek8 (Pa) |
         ((UINT32)SvmApPeek8 (Pa + 1) << 8) |
         ((UINT32)SvmApPeek8 (Pa + 2) << 16) |
         ((UINT32)SvmApPeek8 (Pa + 3) << 24);
}

STATIC
UINT64
SvmApPeek64 (
  IN UINT64  Pa
  )
{
  return (UINT64)SvmApPeek32 (Pa) |
         ((UINT64)SvmApPeek32 (Pa + 4) << 32);
}

/**
  TRUE for a canonical kernel virtual address (top sixteen bits all ones, in
  the kernel half).  Used only as corroboration on the two kernel pointers a
  Windows low stub stores at +0x70/+0x78; `+0x78` is the page's kernel VA, not
  its physical address, in all five surveyed builds.
**/
STATIC
BOOLEAN
SvmApIsKernelVa (
  IN UINT64  Va
  )
{
  return (BOOLEAN)(((Va >> 48) & 0xFFFFULL) == 0xFFFFULL &&
                   (Va >= 0xFFFF800000000000ULL));
}

/**
  The Windows x64 low-stub structural identity (docs/SVM_AP_TRAMPOLINE.md
  section 4.5), checked on a page-aligned physical address P below the
  VGA/ROM hole:

    * +0x0E holds P + 0x18 (the LGDT base: the only exact self-PA derivative);
    * offset 0 is the 3-byte real-mode `jmp rel16` E9 4D 06 to P + 0x650 -
      NOT a 5-byte `jmp rel32` to +0x652 (the SIPI context is 16-bit);
    * +0x60/+0x66 are two PAs inside the page, exactly 0x5E apart (the block
      offsets themselves drift: 22000.556 shifts both by -3);
    * +0x64 is 0x30 and +0x6A is 0x10 (the far-jump ABI constants);
    * the stub entry at +0x650 starts FA 66 2B C0 8C C8 8E D8;
    * +0x70 (HalpLMStub) and +0x78 (the page's kernel VA) are canonical kernel
      VAs.

  Nothing here compares a field to an absolute block offset or to P itself;
  those checks fail real builds (0/5) and are forbidden.
**/
STATIC
BOOLEAN
SvmApIsWindowsTrampoline (
  IN UINT64  Pa
  )
{
  STATIC CONST UINT8  StubEntry[8] = {
    0xFA, 0x66, 0x2B, 0xC0, 0x8C, 0xC8, 0x8E, 0xD8
  };
  UINT32  Block1;
  UINT32  Block2;
  UINTN   Index;

  if (SvmApPeek8 (Pa) != 0xE9) {
    return FALSE;
  }
  if (SvmApPeek16 (Pa + 1) != 0x064D) {
    return FALSE;
  }
  if (SvmApPeek32 (Pa + SVM_AP_WIN_LGDT_OFF) != (UINT32)(Pa + 0x18)) {
    return FALSE;
  }
  Block1 = SvmApPeek32 (Pa + SVM_AP_WIN_BLOCK1_OFF);
  Block2 = SvmApPeek32 (Pa + SVM_AP_WIN_BLOCK2_OFF);
  if ((Block1 <= Pa) || (Block1 >= (Pa + 0x1000))) {
    return FALSE;
  }
  if ((Block2 <= Pa) || (Block2 >= (Pa + 0x1000))) {
    return FALSE;
  }
  if ((Block1 + SVM_AP_WIN_BLOCK_GAP) != Block2) {
    return FALSE;
  }
  if (SvmApPeek16 (Pa + SVM_AP_WIN_BLOCK1_LEN) != 0x30) {
    return FALSE;
  }
  if (SvmApPeek16 (Pa + SVM_AP_WIN_BLOCK2_LEN) != 0x10) {
    return FALSE;
  }
  for (Index = 0; Index < sizeof (StubEntry); Index++) {
    if (SvmApPeek8 (Pa + SVM_AP_WIN_STUB_OFF + Index) != StubEntry[Index]) {
      return FALSE;
    }
  }
  if (!SvmApIsKernelVa (SvmApPeek64 (Pa + SVM_AP_WIN_LMSTUB_OFF))) {
    return FALSE;
  }
  if (!SvmApIsKernelVa (SvmApPeek64 (Pa + SVM_AP_WIN_VA_OFF))) {
    return FALSE;
  }
  return TRUE;
}

/**
  The Linux x86-64 real-mode blob's structural identity (docs/SVM_AP_TRAMPOLINE.md
  section 3.1), checked on a page-aligned physical address P:

    * u32[P+0] == u32[P+8] == T, T page-aligned inside [P+0x1000, P+0x8000);
    * u32[P+4] (ro_end) lies inside [T, P+64 KiB);
    * at T: FA 0F 09 EA (`cli; wbinvd; ljmpw`);
    * the ljmpw operand is SELF-REFERENTIAL: u16[T+4] == (T-P)+8 and
      u16[T+6] == P>>4.  This is the strongest Linux invariant known - the
      boot relocation rewrites exactly that one 16-bit relocation - and it is
      why a byte-copy of the page at a different address cannot pass.

  The SIPI vector is T >> 12 = (P >> 12) + 1 - the code page, NOT the header
  page.  That is the trap this predicate exists to encode.
**/
STATIC
BOOLEAN
SvmApIsLinuxTrampoline (
  IN  UINT64  Pa,
  OUT UINT32  *Vv
  )
{
  UINT64  T;
  UINT32  RoEnd;

  T = SvmApPeek32 (Pa);
  if ((T & 0xFFFULL) != 0) {
    return FALSE;
  }
  if ((T < (Pa + 0x1000)) || (T >= (Pa + 0x8000))) {
    return FALSE;
  }
  if (SvmApPeek32 (Pa + 8) != (UINT32)T) {
    return FALSE;
  }
  RoEnd = SvmApPeek32 (Pa + 4);
  if ((RoEnd < T) || (RoEnd > (Pa + 0x10000))) {
    return FALSE;
  }
  if ((SvmApPeek8 (T) != 0xFA) || (SvmApPeek8 (T + 1) != 0x0F) ||
      (SvmApPeek8 (T + 2) != 0x09) || (SvmApPeek8 (T + 3) != 0xEA)) {
    return FALSE;
  }
  if (SvmApPeek16 (T + 4) != (UINT16)((T - Pa) + 8)) {
    return FALSE;
  }
  if (SvmApPeek16 (T + 6) != (UINT16)(Pa >> 4)) {
    return FALSE;
  }
  if (Vv != NULL) {
    *Vv = (UINT32)(T >> 12);
  }
  return TRUE;
}

/**
  TRUE when the 9-character system root in KUSER_SHARED_DATA.NtSystemRoot is
  `<drive>:\WINDOWS` or `<drive>:\WINNT` (ASCII, case-insensitive).  Any drive
  letter is accepted; an unrecognised root refuses, which only costs the fast
  path.
**/
STATIC
BOOLEAN
SvmApRootIsWindows (
  IN CONST UINT8  *Root
  )
{
  CHAR8  Ascii[10];
  UINTN  Index;

  for (Index = 0; Index < 10; Index++) {
    if (Root[Index * 2 + 1] != 0) {
      return FALSE;
    }
    Ascii[Index] = (CHAR8)Root[Index * 2];
    if ((Ascii[Index] >= 'a') && (Ascii[Index] <= 'z')) {
      Ascii[Index] = (CHAR8)(Ascii[Index] - 'a' + 'A');
    }
  }
  if ((Ascii[0] < 'A') || (Ascii[0] > 'Z') ||
      (Ascii[1] != ':') || (Ascii[2] != '\\') ||
      (Ascii[3] != 'W') || (Ascii[4] != 'I') || (Ascii[5] != 'N')) {
    return FALSE;
  }
  if ((Ascii[6] == 'D') && (Ascii[7] == 'O') &&
      (Ascii[8] == 'W') && (Ascii[9] == 'S')) {
    return TRUE;
  }
  //
  // "C:\WINNT" (a pre-10 root, kept because the build gate, not the root,
  // decides the version).
  //
  if ((Ascii[6] == 'N') && (Ascii[7] == 'T') && (Ascii[8] == 0)) {
    return TRUE;
  }
  return FALSE;
}

/**
  Read KUSER_SHARED_DATA at one of its two fixed VAs and decide whether it
  identifies a Windows 10/11 x64 desktop build in the validated range.

  Positive identification, all of it required:
    * NtMajorVersion == 10, NtMinorVersion == 0;
    * 19041 <= NtBuildNumber <= 26100 (pre-19041 has no low-stub code in
      ntoskrnl; post-26100 is unvalidated);
    * NtProductType == VER_NT_WORKSTATION (a Server build such as 20348 refuses
      even though its number is inside the range);
    * ProductTypeIsValid != 0;
    * NativeProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64;
    * NtSystemRoot is a Windows root (corroboration against a random page).

  The read goes through the guest's OWN page tables: the shared page lives at
  a physical address the OS chose, and the kernel VA is what the guest's
  mappings describe.  A fault refuses - never guessed.
**/
STATIC
BOOLEAN
SvmApWindowsBuildAt (
  IN SVM_VMCB  *Vmcb,
  IN UINT64     KuserVa
  )
{
  UINT8   Version[SVM_AP_KUSER_VERSION_LEN];
  UINT8   Root[SVM_AP_KUSER_ROOT_LEN];
  UINT32  Build;
  UINT32  Product;
  UINT32  Major;
  UINT32  Minor;
  UINT16  Arch;

  if (EFI_ERROR (SvmReadGuestLinearForAp (
                   Vmcb,
                   KuserVa + SVM_AP_KUSER_VERSION_OFF,
                   Version,
                   sizeof (Version)
                   ))) {
    return FALSE;
  }
  if (EFI_ERROR (SvmReadGuestLinearForAp (
                   Vmcb,
                   KuserVa + SVM_AP_KUSER_ROOT_OFF,
                   Root,
                   sizeof (Root)
                   ))) {
    return FALSE;
  }

  Build   = (UINT32)Version[0] | ((UINT32)Version[1] << 8) |
            ((UINT32)Version[2] << 16) | ((UINT32)Version[3] << 24);
  Product = (UINT32)Version[4] | ((UINT32)Version[5] << 8) |
            ((UINT32)Version[6] << 16) | ((UINT32)Version[7] << 24);
  Arch    = (UINT16)((UINT16)Version[10] | ((UINT16)Version[11] << 8));
  Major   = (UINT32)Version[12] | ((UINT32)Version[13] << 8) |
            ((UINT32)Version[14] << 16) | ((UINT32)Version[15] << 24);
  Minor   = (UINT32)Version[16] | ((UINT32)Version[17] << 8) |
            ((UINT32)Version[18] << 16) | ((UINT32)Version[19] << 24);

  if ((Major != 10) || (Minor != 0)) {
    return FALSE;
  }
  if ((Build < SVM_AP_VV_MIN_BUILD) || (Build > SVM_AP_VV_MAX_BUILD)) {
    return FALSE;
  }
  if (Product != SVM_AP_VV_PRODUCT_NT) {
    return FALSE;
  }
  if (Version[8] == 0) {           // ProductTypeIsValid
    return FALSE;
  }
  if (Arch != SVM_AP_VV_ARCH_AMD64) {
    return FALSE;
  }
  return SvmApRootIsWindows (Root);
}

/**
  The Windows half of the scan gate.  Both fixed aliases of KUSER_SHARED_DATA
  are tried because a KVA-shadow kernel may drop the user alias; the kernel VA
  is the one every kernel address space carries.
**/
STATIC
BOOLEAN
SvmApWindowsIdentified (
  IN SVM_VMCB  *Vmcb
  )
{
  if ((Vmcb == NULL) || ((Vmcb->Save.Cr0 & BIT31) == 0) ||
      ((Vmcb->Save.Cs.Attrib & 0x0200u) == 0)) {
    return FALSE;
  }
  if (SvmApWindowsBuildAt (Vmcb, SVM_AP_KUSER_KERNEL_VA)) {
    return TRUE;
  }
  return SvmApWindowsBuildAt (Vmcb, SVM_AP_KUSER_USER_VA);
}

/**
  Tier 1: the once-per-boot scan.  Walk the RAM below the VGA/ROM hole in page
  steps, evaluate the Windows predicate only when the Windows build gate
  admitted the guest, and the Linux predicate only in a 64-bit guest.  Accept
  EXACTLY ONE total match; anything else (zero, two, or a hit outside the
  8-bit SIPI vector range) is a named refusal and the cache/capture tiers
  follow.

  A hit fills the cache (the same VV a capture would publish) and is published
  to the waiting AP by SvmApVvResolve().  The scan does NOT read the ICR.
**/
STATIC
VOID
SvmApVvScan (
  IN OUT SVM_VMCB  *Vmcb
  )
{
  UINT64   Pa;
  UINTN    Matches;
  UINT32   WinMatches;
  UINT32   LinMatches;
  UINT32   HitPa;
  UINT32   HitVv;
  UINT32   HitOs;
  UINT32   LinVv;
  BOOLEAN  WindowsId;
  BOOLEAN  LongMode;

  WindowsId = SvmApWindowsIdentified (Vmcb);
  LongMode  = (BOOLEAN)((Vmcb != NULL) &&
                        ((Vmcb->Save.Cs.Attrib & 0x0200u) != 0));
  Matches    = 0;
  WinMatches = 0;
  LinMatches = 0;
  HitPa      = 0;
  HitVv      = 0;
  HitOs      = SVM_AP_VV_OS_NONE;

  mSvmApVvScans++;

  for (Pa = SVM_AP_SCAN_BASE; Pa < SVM_AP_SCAN_LIMIT; Pa += SVM_AP_SCAN_STRIDE) {
    if (WindowsId && SvmApIsWindowsTrampoline (Pa)) {
      WinMatches++;
      Matches++;
      if (Matches == 1) {
        HitPa = (UINT32)Pa;
        HitVv = (UINT32)(Pa >> 12);
        HitOs = SVM_AP_VV_OS_WINDOWS;
      }
    }
    if (LongMode && SvmApIsLinuxTrampoline (Pa, &LinVv)) {
      LinMatches++;
      Matches++;
      if (Matches == 1) {
        HitPa = (UINT32)Pa;
        HitVv = LinVv;
        HitOs = SVM_AP_VV_OS_LINUX;
      }
    }
  }

  mSvmApVvScanDone = TRUE;

  if ((Matches == 1) && (HitVv != 0) && (HitVv <= 0xFF)) {
    mSvmApVvCacheVv    = HitVv;
    mSvmApVvCacheSrc   = SVM_AP_VV_SRC_SCAN;
    mSvmApVvCacheValid = TRUE;
    SvmApSerialHost ("\r\n[AP-VV] source=Scan os=");
    SvmApSerialHost (SvmApVvOsName (HitOs));
    SvmApSerialField (" pa=", HitPa);
    SvmApSerialField (" vv=", HitVv);
    SvmApSerialField (" scans=", mSvmApVvScans);
    SvmApSerialField (" icr_reads=", mSvmApVvIcrReads);
    SvmApSerialHost ("\r\n");
  } else {
    SvmApSerialHost ("\r\n[AP-VV] source=Scan-Refused why=");
    SvmApSerialHost ((Matches == 0) ? "no-match" : "ambiguous");
    SvmApSerialField (" count=", (UINT32)Matches);
    SvmApSerialField (" win=", WinMatches);
    SvmApSerialField (" lin=", LinMatches);
    SvmApSerialField (" gate=", WindowsId ? 1u : 0u);
    SvmApSerialField (" scans=", mSvmApVvScans);
    SvmApSerialHost ("\r\n");
  }
}

/**
  Settle the NMI doorbell once the capture has a VV, and report the resolved
  mask.

  The NMI intercept is deliberately NOT dropped here.  It is armed at launch
  and must stay armed for the guest's whole life: an AP's ring loop can still
  have rings in flight - and a pending NMI latched at the sender - when the
  capture resolves, and dropping the guard at that moment delivered the
  latched NMI straight to the Windows guest as a hardware NMI.  Measured on
  WinPE AMD-V run 50348414996: the capture resolved on the first ring while the
  AP kept ringing during the BSP's scan, the old `[AP-VV-DB] drop` cleared the
  intercept, and the guest bugchecked NMI_HARDWARE_FAILURE (0x80).  Every NMI
  is classified by the AP's DoorbellSeq != DoorbellAck flag in
  SvmApHandleNmi(): in-flight/later rings are consumed in the host (host-take
  + ack), and only a real NMI (Seq == Ack) is forwarded once through EVENTINJ
  - the same shape KVM uses with INTERCEPT_NMI left set.
**/
STATIC
VOID
SvmApVvDoorbellSettle (
  IN OUT SVM_VMCB  *Vmcb
  )
{
  UINTN   Cpu;
  UINT32  Mask;

  if (Vmcb == NULL) {
    return;
  }
  Mask = 0;
  for (Cpu = 1; (Cpu < mSvmApMachineCpus) && (Cpu < 32); Cpu++) {
    if ((mSvmApStatusPa[Cpu] != 0) &&
        (((SVM_AP_PARK_STATUS *)(UINTN)mSvmApStatusPa[Cpu])->VvValid != 0)) {
      Mask |= (UINT32)1 << Cpu;
    }
  }
  SvmApSerialHost ("\r\n[AP-VV-DB] keep");
  SvmApSerialField (" resolved=", Mask);
  SvmApSerialField (" cpus=", (UINT32)mSvmApMachineCpus);
  SvmApSerialHost ("\r\n");
}

/**
  Stamp this boot's SIPI vector into every AP's status page.

  The OS's trampoline vector does not change during a boot, and an AP can be
  brought up again (an INIT while it was running, a retried CPU up).  Publishing
  the resolution to all APs - not just the one whose INIT triggered it - means a
  later INIT needs neither the ICR capture nor the NMI doorbell: the AP finds the
  vector already stamped and starts.  The NMI intercept nonetheless stays armed
  (SvmApVvDoorbellSettle): an in-flight ring is consumed in the host by the
  DoorbellSeq flag, never delivered to the guest.

  The value is the one a scan or a capture produced; a boot that resolved
  nothing stamps nothing and every AP stays parked.
**/
STATIC
VOID
SvmApVvStampAll (
  IN UINT32  Vv
  )
{
  UINTN                Cpu;
  SVM_AP_PARK_STATUS   *Status;

  if ((Vv == 0) || (Vv > 0xFFu) || (mSvmApMachineCpus <= 1) ||
      (mSvmApMachineCpus > SVM_MAX_VCPU)) {
    return;
  }
  for (Cpu = 1; Cpu < mSvmApMachineCpus; Cpu++) {
    if (mSvmApStatusPa[Cpu] == 0) {
      continue;
    }
    Status = (SVM_AP_PARK_STATUS *)(UINTN)mSvmApStatusPa[Cpu];
    if ((Status->VvValid != 0) && (Status->Vv == Vv)) {
      continue;
    }
    Status->Vv      = Vv;
    Status->VvValid = 1;
    mSvmApVvPublishes++;
    //
    // The cache tier applied to an AP other than the one whose INIT triggered
    // the resolution.  The line says so with the tier's own vocabulary, so a
    // log still shows which source answered for each AP.
    //
    SvmApSerialHost ("\r\n[AP-VV] source=Cache origin=");
    SvmApSerialHost (SvmApVvSourceName (mSvmApVvCacheSrc));
    SvmApSerialField (" vv=", Vv);
    SvmApSerialField (" ap=", Status->ApicId);
    SvmApSerialHost ("\r\n");
  }
  MemoryFence ();
}

/**
  Publish VV into one parked AP's status page - the exact slot the ICR capture
  publishes to - and say which tier answered.  `Origin` names where the value
  first came from (Scan or Icr); `Source` names why this AP got it (Scan on the
  boot's first resolution, Cache on every later AP).
**/
STATIC
BOOLEAN
SvmApVvPublish (
  IN OUT SVM_AP_PARK_STATUS  *Status,
  IN     UINT32               Vv,
  IN     UINT32               Source,
  IN     UINT32               Origin
  )
{
  if ((Status == NULL) || (Vv == 0) || (Vv > 0xFF)) {
    return FALSE;
  }
  Status->Vv      = Vv;
  Status->VvValid = 1;
  MemoryFence ();
  mSvmApVvPublishes++;
  SvmApSerialHost ("\r\n[AP-VV] source=");
  SvmApSerialHost (SvmApVvSourceName (Source));
  SvmApSerialHost (" origin=");
  SvmApSerialHost (SvmApVvSourceName (Origin));
  SvmApSerialField (" vv=", Vv);
  SvmApSerialField (" ap=", Status->ApicId);
  SvmApSerialField (" scans=", mSvmApVvScans);
  SvmApSerialField (" icr_reads=", mSvmApVvIcrReads);
  SvmApSerialHost ("\r\n");
  SvmApVvStampAll (Vv);
  return TRUE;
}

/**
  The first parked AP whose INIT is pending and which has NOT been given a VV
  yet.  The extra `VvValid == 0` test is what keeps one AP from being published
  twice: an AP whose stub has not yet set `Starting` is still `InitSeen == 1`.
**/
STATIC
SVM_AP_PARK_STATUS *
SvmApVvFirstUnresolved (
  VOID
  )
{
  UINTN                Cpu;
  SVM_AP_PARK_STATUS   *Status;

  if ((mSvmApMachineCpus <= 1) || (mSvmApMachineCpus > SVM_MAX_VCPU)) {
    return NULL;
  }
  for (Cpu = 1; Cpu < mSvmApMachineCpus; Cpu++) {
    if (mSvmApStatusPa[Cpu] == 0) {
      continue;
    }
    Status = (SVM_AP_PARK_STATUS *)(UINTN)mSvmApStatusPa[Cpu];
    if ((Status->InitSeen == 1) &&
        (Status->Starting == 0) &&
        (Status->StartExitCode == 0) &&
        (Status->StartTimeout == 0) &&
        (Status->VvValid == 0)) {
      return Status;
    }
  }
  return NULL;
}

/**
  Tiers 1 and 2: resolve the waiting AP's VV without touching the ICR.

  Returns TRUE when a VV was published (the AP may start now), FALSE when the
  scan refused and no cached VV exists - the caller then falls to the capture
  tier.  The scan is attempted at most once per boot; every later resolution
  is served from the cache, and the cache never re-reads the ICR and never
  re-scans.
**/
STATIC
BOOLEAN
SvmApVvResolve (
  IN OUT SVM_VMCB  *Vmcb
  )
{
  SVM_AP_PARK_STATUS  *Status;
  BOOLEAN             Ok;

  if (!mSvmApPrepared || (mSvmApMachineCpus <= 1) ||
      (mSvmApMachineCpus > SVM_MAX_VCPU)) {
    return FALSE;
  }

  Status = SvmApVvFirstUnresolved ();
  if (Status == NULL) {
    return FALSE;
  }

  if (!mSvmApVvScanDone) {
    SvmApVvScan (Vmcb);
    if (mSvmApVvCacheValid) {
      Ok = SvmApVvPublish (
             Status,
             mSvmApVvCacheVv,
             SVM_AP_VV_SRC_SCAN,
             mSvmApVvCacheSrc
             );
      SvmApVvDoorbellSettle (Vmcb);
      return Ok;
    }
    return FALSE;
  }

  if (mSvmApVvCacheValid) {
    Ok = SvmApVvPublish (
           Status,
           mSvmApVvCacheVv,
           SVM_AP_VV_SRC_CACHE,
           mSvmApVvCacheSrc
           );
    SvmApVvDoorbellSettle (Vmcb);
    return Ok;
  }
  return FALSE;
}

/**
  Clear the cache and the "scan already ran" flag at a boot/resume boundary.

  S3/resume is the case the cache cannot survive: every CPU is reset, the APs
  are no longer parked in their VMCBs, and the OS re-runs AP bring-up with a
  possibly different trampoline.  The SVM backend has no S3 re-arm path yet
  (docs/SVM_DESIGN.md section 13.7 item 7), so in this product the boundary is
  reached at driver init / launch preparation (the post-reset firmware re-runs
  the driver, and this is called there), and any future S3 entry must call it
  before AP bring-up.  The capture state is reset with the cache: an old
  window must not silence a new boot's capture.
**/
VOID
SvmApVvInvalidate (
  IN CONST CHAR8  *Why
  )
{
  mSvmApVvScanDone   = FALSE;
  mSvmApVvCacheValid = FALSE;
  mSvmApVvCacheVv    = 0;
  mSvmApVvCacheSrc   = SVM_AP_VV_SRC_NONE;
  mSvmApVvScans      = 0;
  mSvmApVvIcrReads   = 0;
  mSvmApVvPublishes  = 0;

  mSvmApIcrDone       = FALSE;
  mSvmApIcrSuccess    = FALSE;
  mSvmApIcrArmedMask  = 0;
  mSvmApIcrPolls      = 0;
  mSvmApIcrNarrowed   = 0;
  mSvmApIcrLastIcrLo  = 0;
  mSvmApIcrLastIcrHi  = 0;
  mSvmApIcrExitCode   = 0;
  mSvmApIcrExitRip    = 0;
  mSvmApIcrVv         = 0;
  mSvmApIcrReported   = FALSE;
  mSvmApStartReported = 0;
  ZeroMem (mSvmApTraceShown, sizeof (mSvmApTraceShown));

  SvmApSerialHost ("\r\n[AP-VV-INVALIDATE] ");
  SvmApSerialHost ((Why == NULL) ? "boot" : Why);
  SvmApSerialHost ("\r\n");
}

/**
  Disarm the clock intercepts of the capture window in this VMCB.  The bits
  take effect at the next VMRUN, which is the one the dispatcher performs
  after this exit returns.

  The NMI doorbell is NOT part of this: with the VV cascade, a later parked
  AP's INIT must still ring the sender so its cache resolution can run before
  the stub's bound.  The NMI intercept is never dropped at all: it stays armed
  for the guest's lifetime so in-flight rings are consumed in the host rather
  than delivered to the guest as real NMIs (SvmApVvDoorbellSettle()).
**/
STATIC
VOID
SvmApIcrDisarm (
  IN OUT SVM_VMCB  *Vmcb
  )
{
  Vmcb->Control.Intercept &= ~((UINT64)SVM_INTERCEPT_PAUSE |
                               (UINT64)SVM_INTERCEPT_RDTSC);
}

/**
  Arm PAUSE (bit 23) + RDTSC (bit 14) and start the capture window.  Called
  from two places, both on the sender CPU: the NMI doorbell (the deterministic
  entry) and SvmApIcrMaybeArm() (the opportunistic one, kept for the case where
  the OS/launcher takes an interceptable exit between the AP's INIT and the
  STARTUP).  The NMI intercept stays armed: real NMIs inside the window are
  still forwarded through the host.
**/
STATIC
VOID
SvmApIcrArmNow (
  IN OUT SVM_VMCB  *Vmcb,
  IN     BOOLEAN    ViaDoorbell
  )
{
  if ((mSvmApIcrArmedMask & (UINTN)1) != 0) {
    //
    // Already armed.  Do not restart the TSC/poll window: a second trigger
    // must not extend the bound the first one started.
    //
    return;
  }
  Vmcb->Control.Intercept |= ((UINT64)SVM_INTERCEPT_PAUSE |
                              (UINT64)SVM_INTERCEPT_RDTSC);
  mSvmApIcrArmedMask = (UINTN)1;
  mSvmApIcrArmTsc    = AsmReadTsc ();
  mSvmApIcrPolls     = 0;
  mSvmApIcrNarrowed  = 0;
  SvmApSerialHost (ViaDoorbell ? "\r\n[AP-ICR-ARM] via NMI doorbell"
                           : "\r\n[AP-ICR-ARM] via sender exit");
}

/**
  Close the window with the named refusal: disarm PAUSE/RDTSC, never publish
  VV, and leave the AP parked (the one-CPU pin stands).  Called on the
  poll/TSC bounds, on the sender's HLT, and from the capture handler when the
  sampled ICR is not a STARTUP for one of our APs.
**/
STATIC
VOID
SvmApIcrMiss (
  IN OUT SVM_VMCB  *Vmcb,
  IN     CONST CHAR8  *Why
  )
{
  SvmApIcrDisarm (Vmcb);
  //
  // The NMI intercept (when the doorbell is armed) is NOT dropped here: a ring
  // can still be in flight or latched, and dropping it would deliver that NMI
  // to the guest as real.  mSvmApIcrDone stops SvmApHandleNmi() from sampling
  // again on later rings (the pin stands); they are consumed by their
  // DoorbellSeq flag like every other doorbell NMI.
  //
  mSvmApIcrDone = TRUE;
  SvmApSerialHost ("\r\n[AP-ICR-MISS] ");
  SvmApSerialHost (Why);
  SvmApSerialHexHost (" polls=", mSvmApIcrPolls);
  SvmApSerialHexHost (" icr=", mSvmApIcrLastIcrLo |
                             (mSvmApIcrLastIcrHi & 0xFF000000u));
  SvmApSerialHost ("\r\n");
}

/**
  The bounds, checked on every sender exit (not only on a clock exit): with the
  NMI intercept armed, a real NMI can bring us here even when the guest never
  executes PAUSE/RDTSC, and that exit must be able to close a window whose
  clock never came.  A miss never publishes VV.
**/
STATIC
VOID
SvmApIcrSweep (
  IN OUT SVM_VMCB  *Vmcb
  )
{
  UINT64  Now;

  if (((mSvmApIcrArmedMask & (UINTN)1) == 0) || mSvmApIcrDone) {
    return;
  }

  if (mSvmApIcrPolls >= SVM_AP_ICR_MAX_POLLS) {
    SvmApIcrMiss (Vmcb, "poll-limit");
    return;
  }

  Now = AsmReadTsc ();
  if ((Now - mSvmApIcrArmTsc) > SVM_AP_ICR_TSC_WINDOW) {
    SvmApIcrMiss (Vmcb, "window");
  }
}

/**
  Record one exit of an OS-started AP in that AP's status page.

  Called from SvmExitDispatch() for a started AP.  Memory, not a serial line:
  the AP and the BSP write the same UART, and the AP's bytes are measurably lost
  under the BSP's DEBUG stream.  The sender's own exit path prints the record
  (SvmApIcrReportStart), which is one writer on one CPU.

  Bounded and lossy on purpose: the first SVM_AP_TRACE_MAX exits are enough to
  name where a start went, and writing more would need a lock the AP cannot take.
**/
VOID
SvmApTraceExit (
  IN UINTN   CpuIndex,
  IN UINT32  ExitCode,
  IN UINT64  GuestRip,
  IN UINT64  GuestCr0,
  IN UINT64  GuestCr4
  )
{
  SVM_AP_PARK_STATUS  *Status;
  UINT32               Count;

  Status = SvmApStatus (CpuIndex);
  if (Status == NULL) {
    return;
  }
  Count = Status->ApTraceCount;
  if (Count >= SVM_AP_TRACE_MAX) {
    return;
  }
  Status->ApTrace[Count][0] = ExitCode;
  Status->ApTrace[Count][1] = (UINT32)GuestRip;
  Status->ApTrace[Count][2] = (UINT32)GuestCr0;
  Status->ApTrace[Count][3] = (UINT32)GuestCr4;
  MemoryFence ();
  Status->ApTraceCount = Count + 1;
}

/**
  Report every AP whose start VMRUN has been entered, once per AP, from the
  sender's own exit path.

  This is the *readable* half of the AP-start evidence.  The AP prints its own
  `[AP-START]` line, but it prints it from another CPU and through a UART it
  shares with this CPU's DEBUG stream; measured on the 2-CPU arm, an AP's line
  arrived truncated (`[AP-RUN] cp u`) while the BSP was writing.  So the same
  facts - which vector, which CS base, which start count - are also published
  into the AP's status page, and this function prints them from the one CPU whose
  serial writes the log is built around.

  The report does not depend on the ICR capture: a scan-resolved start has no
  captured ICR at all, and it must be reported the same way.
**/
STATIC
VOID
SvmApIcrReportStart (
  VOID
  )
{
  UINTN                Cpu;
  SVM_AP_PARK_STATUS   *Status;

  if ((mSvmApMachineCpus <= 1) || (mSvmApMachineCpus > SVM_MAX_VCPU)) {
    return;
  }
  for (Cpu = 1; Cpu < mSvmApMachineCpus; Cpu++) {
    if (mSvmApStatusPa[Cpu] == 0) {
      continue;
    }
    Status = (SVM_AP_PARK_STATUS *)(UINTN)mSvmApStatusPa[Cpu];
    if ((Status->ApStarts == 0) || (Status->Starting == 0)) {
      continue;
    }
    if ((mSvmApStartReported & ((UINTN)1 << Cpu)) == 0) {
    mSvmApStartReported |= ((UINTN)1 << Cpu);
    mSvmApIcrReported   = TRUE;
    SvmApSerialHost ("\r\n[AP-START]");
    SvmApSerialHexHost (" cpu=", (UINT32)Cpu);
    SvmApSerialHexHost (" vv=", Status->Vv);
    SvmApSerialHexHost (" csbase=", Status->StartCsBase);
    SvmApSerialHexHost (" starts=", Status->ApStarts);
    SvmApSerialHexHost (" exit=", Status->StartExitCode);
    SvmApSerialHexHost (" rip=", Status->StartRip);
    SvmApSerialHost ("\r\n");

    //
    // The vector's first bytes, read by THIS cpu from guest physical memory:
    // the vector came from the scan/capture, and the AP is about to execute
    // whatever is there.  Zeros or 0xFF would mean the answer was stale.
    //
    if ((Status->Vv != 0) && (Status->Vv <= 0xFFu)) {
      UINT8   *Page = (UINT8 *)(UINTN)((UINT32)Status->Vv << 12);
      UINTN    Index;

      SvmApSerialHost ("[AP-VECTOR]");
      SvmApSerialHexHost (" vv=", Status->Vv);
      for (Index = 0; Index < 8; Index++) {
        SvmApSerialHexHost (" ", Page[Index]);
      }
      SvmApSerialHost ("\r\n");
    }
    }

    //
    // The AP's exits as it recorded them, printed as they appear.  `code` is
    // the SVM exit code (0x72 CPUID, 0x7C MSR, 0x7B I/O, 0x78 HLT, 0x63 INIT,
    // ...).  No entry after a start means the AP never reached an interceptable
    // instruction - it is spinning somewhere in its own trampoline, which the
    // code bytes above then identify.
    //
    while (mSvmApTraceShown[Cpu] < Status->ApTraceCount) {
      UINT32  Slot = mSvmApTraceShown[Cpu];

      mSvmApTraceShown[Cpu] = Slot + 1;
      SvmApSerialHost ("[AP-EXIT]");
      SvmApSerialHexHost (" #", Slot + 1);
      SvmApSerialHexHost (" code=", Status->ApTrace[Slot][0]);
      SvmApSerialHexHost (" rip=", Status->ApTrace[Slot][1]);
      SvmApSerialHexHost (" cr0=", Status->ApTrace[Slot][2]);
      SvmApSerialHexHost (" cs=", Status->ApTrace[Slot][3]);
      SvmApSerialHost ("\r\n");
    }
  }
}

/**
  The arming half.  Called on every #VMEXIT of the virtualized BSP.

  The first exit this code sees after a parked AP reports InitSeen arms both
  clock bits in the launch VMCB.  That is the "between the AP's intercepted
  INIT and the first sample" point: the AP has already taken the sender's INIT
  (InitSeen), and no STARTUP has been sampled yet.  The exit that triggers the
  arm can be any intercepted event (in the CI rig it is the launcher's COM1
  marker between its INIT and its STARTUP).  If no such exit occurs before the
  STARTUP, the capture cannot be armed and the bounded refusal later in this
  file keeps the one-CPU pin.

  Only CPU0 can be the sender here: the deferred launch virtualizes the BSP,
  and every AP is parked inside its own VMCB (it cannot issue an IPI).
**/
BOOLEAN
SvmApIcrMaybeArm (
  IN OUT SVM_VMCB  *Vmcb,
  IN     UINTN      CpuIndex
  )
{
  if ((Vmcb == NULL) || (CpuIndex != 0)) {
    return FALSE;
  }

  //
  // Report the started AP even after the capture is decided: the started
  // guest's HLT exit and its RIP/RAX/CS.base are recorded on the AP and only
  // the sender's later exits can print them.
  //
  SvmApIcrReportStart ();

  //
  // Check the window bounds on every exit, not only on a clock exit: with the
  // NMI intercept armed this runs on real-NMI exits too, and a window whose
  // clock never came must still close by name.
  //
  SvmApIcrSweep (Vmcb);

  if (!mSvmApPrepared || (mSvmApMachineCpus <= 1) ||
      (mSvmApMachineCpus > SVM_MAX_VCPU)) {
    return FALSE;
  }

  //
  // Tiers 1 and 2 first: the scan (once per boot) and then the cache.  A
  // resolution publishes VV and the AP starts without any ICR read; while a
  // VV is cached the capture is not armed at all.
  //
  if (SvmApVvResolve (Vmcb)) {
    return TRUE;
  }
  if (mSvmApVvCacheValid) {
    //
    // The VV is known but the AP it belongs to is already resolved (or no AP
    // is waiting): never arm a capture that would only re-read the ICR.
    //
    return FALSE;
  }

  //
  // Tier 3: the capture.  One arm attempt per boot, as before.
  //
  if (mSvmApIcrDone || (mSvmApIcrArmedMask != 0)) {
    return FALSE;
  }

  //
  // With the NMI doorbell armed the sender gets a deterministic exit per AP
  // ring, and SvmApHandleNmi() samples the ICR there.  Arming the clock as
  // well would be strictly worse: an OS's 10 ms INIT-to-SIPI stall runs an
  // RDTSC/PAUSE loop whose exits would hit the poll bound long before the
  // STARTUP, and a named miss would then suppress the doorbell's own samples.
  // So the clock capture is the fallback for a sender that cannot be rung.
  //
  if ((Vmcb->Control.Intercept & SVM_INTERCEPT_NMI) != 0) {
    return FALSE;
  }

  if (SvmApIcrFirstPending () == NULL) {
    return FALSE;
  }

  SvmApIcrArmNow (Vmcb, FALSE);
  return TRUE;
}

/**
  Read the sender's ICR once and publish VV if it is a STARTUP for one of the
  parked APs.

  This is the *sample*: the classification and the publication, without any
  decision about when to look.  Two callers own the timing, and they are the two
  sources the docs describe:

    * the clock capture (SvmApIcrHandleIntercept), which sees the ICR on the
      sender's PAUSE/RDTSC exit after arming - the opportunistic source, and the
      only one on a sender whose NMI doorbell is not available;
    * the NMI doorbell (SvmApHandleNmi), where the AP's own ring gives the
      sender a deterministic exit and this function reads the ICR at that
      moment.  That is what makes a real OS's 10 ms INIT-to-SIPI stall
      affordable: one host read per AP ring instead of a PAUSE storm.

  @retval TRUE   A STARTUP for one of this VMM's APs was published.
**/
STATIC
BOOLEAN
SvmApSampleIcr (
  IN OUT SVM_VMCB  *Vmcb,
  IN     UINT32     ExitCode,
  IN     UINT64     GuestRip
  )
{
  UINT32               IcrLo;
  UINT32               IcrHi;
  UINT32               DeliveryMode;
  UINT32               Shorthand;
  UINT32               DestinationMode;
  UINT32               Vector;
  UINT32               Target;
  UINT32               Level;
  UINT32               Trigger;
  SVM_AP_PARK_STATUS   *Status;

  if (Vmcb == NULL) {
    return FALSE;
  }

  //
  // The sender's local APIC.  xAPIC MMIO is the only ICR on a K8/K10 (there is
  // no x2APIC), and the guest's APIC base is the reset value; a guest that
  // relocated it or enabled x2APIC never reaches this path because the MSR
  // policy refuses those writes (SvmHandleMsrExit's APIC_BASE row).
  //
  IcrLo = *(volatile UINT32 *)(UINTN)SVM_AP_ICR_ICR_LO;
  IcrHi = *(volatile UINT32 *)(UINTN)SVM_AP_ICR_ICR_HI;
  mSvmApVvIcrReads++;
  mSvmApIcrLastIcrLo = IcrLo;
  mSvmApIcrLastIcrHi = IcrHi;

  //
  // Bochs stores reserved bits; silicon reads them as zero.  Compare through
  // the architectural mask (bits 19:0 and 31:24 only) so the classifier does
  // not depend on a model convenience.  The delivery mode is bits 10:8.
  //
  IcrLo        &= SVM_AP_ICR_MASK;
  DeliveryMode  = (IcrLo >> 8) & 7u;
  Shorthand     = (IcrLo >> 18) & 3u;
  DestinationMode = (IcrLo >> 11) & 1u;
  Level         = (IcrLo >> 14) & 1u;
  Trigger       = (IcrLo >> 15) & 1u;
  Vector        = IcrLo & 0xFFu;
  Target        = (IcrHi >> 24) & 0xFFu;

  if ((DeliveryMode != SVM_AP_ICR_DELIVERY_START) ||
      (Vector == 0) ||
      (Shorthand != 0) || (DestinationMode != 0) ||
      (Level != 0) || (Trigger != 0)) {
    return FALSE;
  }

  Status = SvmApIcrFindAp (Target);
  if (Status == NULL) {
    //
    // A STARTUP to some other AP (or shorthand/destination we do not own) is
    // not this capture's sample; count it and keep looking, within bounds.
    //
    SvmApSerial ("\r\n[AP-ICR-OTHER-STARTUP]");
    SvmApSerialHex (" icr=", IcrLo);
    return FALSE;
  }

  //
  // THE SAMPLE.  VV is the low eight bits of a STARTUP delivery - the only
  // architectural meaning those bits have in this delivery mode.  Publishing it
  // is the start order for the parked AP's stub.
  //
  Status->Vv      = Vector;
  Status->VvValid = 1;
  MemoryFence ();
  mSvmApIcrSuccess   = TRUE;
  mSvmApIcrDone      = TRUE;
  mSvmApIcrVv        = Vector;
  //
  // Tier 3 produced the boot's VV: join the cache so every later AP is served
  // from tier 2 (and from the stamped status pages) with no second ICR read.
  //
  mSvmApVvCacheVv    = Vector;
  mSvmApVvCacheSrc   = SVM_AP_VV_SRC_ICR;
  mSvmApVvCacheValid = TRUE;
  SvmApIcrDisarm (Vmcb);
  SvmApVvStampAll (Vector);
  SvmApVvDoorbellSettle (Vmcb);
  SvmApSerial ("\r\n[AP-ICR-CAPTURE] source=Icr");
  SvmApSerialHex (" icr=", IcrLo | (IcrHi & 0xFF000000u));
  SvmApSerialHex (" vv=", Vector);
  SvmApSerialHex (" exit=", ExitCode);
  SvmApSerialHex (" rip=", (UINT32)GuestRip);
  SvmApSerialHex (" tsc=", (UINT32)AsmReadTsc ());
  SvmApSerialHex (" scans=", mSvmApVvScans);
  SvmApSerialHex (" icr_reads=", mSvmApVvIcrReads);
  SvmApSerialHex (" nmi=", (UINT32)((Vmcb->Control.Intercept &
                                    SVM_INTERCEPT_NMI) != 0));
  SvmApSerial ("\r\n");
  return TRUE;
}

/**
  The clock half: called for a PAUSE/RDTSC #VMEXIT of the sender while the
  capture is armed.  The intercepted instruction itself is emulated by the
  dispatcher; this function only decides the capture.

  @retval TRUE   The exit belongs to the armed capture (always true while the
                 bits are armed); the caller must emulate and resume.
  @retval FALSE  Not armed; the caller must not swallow PAUSE/RDTSC.
**/
BOOLEAN
SvmApIcrHandleIntercept (
  IN OUT SVM_VMCB  *Vmcb,
  IN     UINT64     ExitCode,
  IN     UINT64     GuestRip,
  IN     UINTN      CpuIndex
  )
{
  UINT32        IcrLo;
  UINT64        Now;
  CONST CHAR8  *Why;

  if ((Vmcb == NULL) || (CpuIndex != 0) ||
      ((mSvmApIcrArmedMask & (UINTN)1) == 0)) {
    return FALSE;
  }

  if (mSvmApIcrDone) {
    //
    // The bits are disarmed in the VMCB, but the VMRUN that carried them is
    // still running: this exit was taken on the old entry.  Swallow it.
    //
    return TRUE;
  }

  mSvmApIcrPolls++;
  mSvmApIcrExitCode = (UINT32)ExitCode;
  mSvmApIcrExitRip  = GuestRip;

  if (SvmApSampleIcr (Vmcb, (UINT32)ExitCode, GuestRip)) {
    return TRUE;
  }
  IcrLo = mSvmApIcrLastIcrLo & SVM_AP_ICR_MASK;

  //
  // First non-STARTUP sample: narrow the arming to PAUSE.  The Windows
  // pre-SIPI stall is a pure RDTSC loop (KeStallExecutionProcessor); leaving
  // RDTSC armed there would turn every iteration into a ~200 us host exit.
  // PAUSE remains armed because the post-SIPI loop
  // (HalpInterruptWaitForProcessorStartUp) executes it every 22 instructions,
  // and Linux's delay_tsc has it too.  This is the measured cost lever; the
  // report names it and the pure-RDTSC HAL (ReactOS) as the trade-off.
  //
  if (mSvmApIcrNarrowed == 0) {
    Vmcb->Control.Intercept &= ~(UINT64)SVM_INTERCEPT_RDTSC;
    mSvmApIcrNarrowed = 1;
    SvmApSerial ("\r\n[AP-ICR-NARROW]");
    SvmApSerialHex (" icr=", IcrLo | (mSvmApIcrLastIcrHi & 0xFF000000u));
  }

  Now  = AsmReadTsc ();
  Why  = NULL;
  if (mSvmApIcrPolls >= SVM_AP_ICR_MAX_POLLS) {
    Why = "poll-limit";
  } else if ((Now - mSvmApIcrArmTsc) > SVM_AP_ICR_TSC_WINDOW) {
    Why = "window";
  }
  if (Why != NULL) {
    SvmApIcrMiss (Vmcb, Why);
  }
  return TRUE;
}

/**
  TRUE once the capture published VV to a parked AP.  Evidence only; the
  launcher observes the AP's own guest-mode marker.
**/
BOOLEAN
SvmApIcrCaptured (
  VOID
  )
{
  return mSvmApIcrSuccess;
}

// ===========================================================================
// The NMI doorbell: the AP's INIT handler rings the sender so the sender gets
// the #VMEXIT its VMCB needs; the sender classifies ours vs real, takes the
// physical NMI in the host and forwards a real one through EVENTINJ type 2.
// ===========================================================================

/**
  True when the launch VMCB should carry SVM_INTERCEPT_NMI: the gate copy was
  installed in this relocated copy and the pre-staging decided an AP exists.
**/
BOOLEAN
SvmApDoorbellArmAtLaunch (
  VOID
  )
{
  return (BOOLEAN)(mSvmApDoorbellCapable && mSvmApPrepared &&
                   (mSvmApMachineCpus > 1) && SvmHostNmiGateReady ());
}

/**
  The old doorbell publish into the sender's "relocated copy".  With the
  single-image early copy the AP pre-stage, the launch and the exit path all run
  in this one image, so every SvmHostSyncScalar() below is an identity no-op;
  the calls are kept as the explicit list of fields the launch and exit path
  read (status page, AP parameter table, APIC-ID map, doorbell scalars, park
  masks), paired with SvmHostCheckCopySync().
**/
VOID
SvmApSyncDoorbellState (
  VOID
  )
{
  SvmHostSyncScalar (&mSvmApStatusPa, sizeof (mSvmApStatusPa));
  SvmHostSyncScalar (&mSvmApMachineCpus, sizeof (mSvmApMachineCpus));
  SvmHostSyncScalar (&mSvmApApicId, sizeof (mSvmApApicId));
  //
  // The pin and the AP parameter table: the launch's CPU-set pin reads them
  // (SvmDeferredLaunch); without them the set would refuse or build a start
  // state from a zero stub address.
  //
  SvmHostSyncScalar (&mSvmApStubPa, sizeof (mSvmApStubPa));
  SvmHostSyncScalar (&mSvmApCanaryPa, sizeof (mSvmApCanaryPa));
  SvmHostSyncScalar (&mSvmApTableCount, sizeof (mSvmApTableCount));
  //
  // The APIC-ID -> CPU-index table, filled by VmxInitApicIdMap() in
  // SvmApPrepareLaunch().  It must be valid before the first exit: an
  // unresolvable id makes VmxGetCurrentCpuIndexByCpuid() return the
  // out-of-range sentinel, and an AP's CPUID/MSR handlers would then write
  // their results into the sentinel GPR file (measured: Linux's verify_cpu()
  // saw a "max basic leaf = 0" and halted the AP in no_longmode,
  // docs/SVM_AP_START.md section 6).
  //
  SvmHostSyncScalar (mApicIdToCpuIndex, sizeof (mApicIdToCpuIndex));
  SvmHostSyncScalar (&mSvmApDoorbellCapable, sizeof (mSvmApDoorbellCapable));
  SvmHostSyncScalar (&mSvmApDoorbellEnable, sizeof (mSvmApDoorbellEnable));
  SvmHostSyncScalar (&mSvmApBspApicId, sizeof (mSvmApBspApicId));
  SvmHostSyncScalar (&mSvmApPrepared, sizeof (mSvmApPrepared));
  //
  // The launch invariant runs before the park, so it must see the pre-staging
  // this image just did.  (The park re-publishes the same fields, but that
  // happens after the launch and cannot satisfy the invariant.)
  //
  SvmHostSyncScalar (&mSvmApStagedMask, sizeof (mSvmApStagedMask));
  SvmHostSyncScalar (&mSvmApParkedMask, sizeof (mSvmApParkedMask));
  SvmHostSyncScalar (&mSvmApAllParked, sizeof (mSvmApAllParked));
  //
  // The VV cascade's state starts clean on every new boot epoch.
  //
  SvmHostSyncScalar (&mSvmApVvScanDone, sizeof (mSvmApVvScanDone));
  SvmHostSyncScalar (&mSvmApVvCacheValid, sizeof (mSvmApVvCacheValid));
  SvmHostSyncScalar (&mSvmApVvCacheVv, sizeof (mSvmApVvCacheVv));
  SvmHostSyncScalar (&mSvmApVvCacheSrc, sizeof (mSvmApVvCacheSrc));
  SvmHostSyncScalar (&mSvmApVvScans, sizeof (mSvmApVvScans));
  SvmHostSyncScalar (&mSvmApVvIcrReads, sizeof (mSvmApVvIcrReads));
  SvmHostSyncScalar (&mSvmApVvPublishes, sizeof (mSvmApVvPublishes));
  //
  // The invariant also asks each staged CPU's status record through
  // SvmApStatus(), i.e. gSvmVcpu[Cpu].Data, which the copy has for CPU0 only
  // until the whole array is published.  Publishing the array also gives the
  // copy the APs' VMCB/code pages, which the exit path may name.
  //
  SvmHostSyncScalar (&gSvmVcpu[0], sizeof (gSvmVcpu));
}

/**
  Find a parked AP whose INIT is pending and whose doorbell has not been
  consumed, and return its status record.
**/
STATIC
SVM_AP_PARK_STATUS *
SvmApDoorbellPending (
  VOID
  )
{
  UINTN                Cpu;
  SVM_AP_PARK_STATUS   *Status;

  if ((mSvmApMachineCpus <= 1) || (mSvmApMachineCpus > SVM_MAX_VCPU)) {
    return NULL;
  }
  for (Cpu = 1; Cpu < mSvmApMachineCpus; Cpu++) {
    if (mSvmApStatusPa[Cpu] == 0) {
      continue;
    }
    Status = (SVM_AP_PARK_STATUS *)(UINTN)mSvmApStatusPa[Cpu];
    if ((Status->InitSeen == 1) &&
        (Status->DoorbellEnable == 1) &&
        (Status->DoorbellSeq != Status->DoorbellAck)) {
      return Status;
    }
  }
  return NULL;
}

/**
  The #VMEXIT(0x61) half of the doorbell.  Runs on the sender's host with
  GIF=0 (the intercepted NMI is still latched: APM Vol. 2 Table 15-13).

  1. Take every pending NMI in the host: STGI releases the latch to the host
     IDT vector 2 gate, CLGI re-masks.  This is what makes forwarding "not
     twice": the physical NMI is consumed here, so the EVENTINJ copy the
     caller sets is the guest's only NMI.
  2. Classify with the AP's status flag.  An outstanding DoorbellSeq is ours:
     consume it, arm PAUSE+RDTSC, and forward only the extra NMIs (a real NMI
     that coalesced into the same take).  No outstanding sequence is real:
     forward it.
  3. If the host gate did not deliver anything, do not inject (that would
     double-deliver a stale NMI); record the zero and keep going.
**/
BOOLEAN
SvmApHandleNmi (
  IN OUT SVM_VMCB  *Vmcb,
  IN     UINTN      CpuIndex,
  OUT    BOOLEAN    *Forward
  )
{
  UINT32               Takes;
  UINT32               Seq;
  UINT32               Ack;
  SVM_AP_PARK_STATUS   *Status;

  *Forward = FALSE;

  if ((Vmcb == NULL) || (CpuIndex != 0)) {
    return FALSE;
  }
  if (!mSvmApDoorbellCapable) {
    return FALSE;
  }

  Takes = SvmHostTakePendingNmi ();
  mSvmApNmiExits++;

  Status = SvmApDoorbellPending ();
  Seq    = (Status == NULL) ? 0 : Status->DoorbellSeq;
  Ack    = (Status == NULL) ? 0 : Status->DoorbellAck;

  if ((Status != NULL) && (Seq != Ack)) {
    //
    // OURS.  The AP set its flag before it wrote the ICR, so an outstanding
    // flag means this exit is the doorbell (or the doorbell plus a real NMI
    // that coalesced into the same latch).  The flag is cleared here, before
    // VMRUN, so a later real NMI is not mistaken for the doorbell.
    //
    Status->DoorbellAck   = Seq;
    Status->DoorbellTakes = Takes;
    if (!mSvmApIcrDone) {
      //
      // The doorbell is the deterministic exit after this AP's INIT, so it is
      // also the resolver's first chance to answer without a capture: try the
      // scan (once) and the cache before looking at the ICR.  A resolution
      // here is what makes the scan tier observable with no ICR read at all.
      //
      // The resolver runs even when a VV is already cached: that is exactly the
      // case of a SECOND AP, whose doorbell must be answered from the cache.
      //
      if (!SvmApVvResolve (Vmcb) && !mSvmApVvCacheValid) {
        if ((Vmcb->Control.Intercept & SVM_INTERCEPT_NMI) != 0) {
          //
          // Deterministic sample: the AP rang because its INIT landed, and a
          // real OS writes the matching STARTUP a few milliseconds later.  Read
          // the sender's ICR HERE, once per ring, instead of arming a PAUSE
          // window: a 10 ms `udelay` between INIT and SIPI is hundreds of
          // thousands of PAUSE exits if armed, and the AP's ring is one exit.
          // The AP rings again a bounded number of times, so a ring that
          // arrives before the STARTUP costs exactly one host read.
          //
          (VOID)SvmApSampleIcr (Vmcb, SVM_EXIT_NMI, 0);
        } else {
          //
          // No NMI intercept on this VMCB: the only remaining source is the
          // opportunistic clock capture.
          //
          SvmApIcrArmNow (Vmcb, TRUE);
        }
      }
    }
    if (Takes > 1) {
      *Forward = TRUE;
      mSvmApRealForwarded++;
      Status->RealForwarded = mSvmApRealForwarded;
      SvmApSerial ("\r\n[AP-ICR-NMI] doorbell+extra");
    } else if (!mSvmApNmiReported) {
      mSvmApNmiReported = TRUE;
      SvmApSerial ("\r\n[AP-ICR-NMI] doorbell");
    }
  } else if (Takes != 0) {
    //
    // REAL.  No doorbell is outstanding: this NMI came from outside the
    // guest.  Forward exactly one (the host-take already consumed the
    // physical edge; the caller's EVENTINJ is the guest's copy).
    //
    *Forward = TRUE;
    mSvmApRealForwarded++;
    if (Status != NULL) {
      Status->RealForwarded = mSvmApRealForwarded;
    }
    SvmApSerial ("\r\n[AP-ICR-NMI] real");
  } else {
    //
    // The NMI was intercepted but the host gate delivered nothing.  Injecting
    // would double-deliver; swallowing the guest's NMI is worse.  Do not
    // inject and name it.
    //
    SvmApSerial ("\r\n[AP-ICR-NMI] host-take=0");
  }

  if (Status != NULL) {
    Status->NmiExits = mSvmApNmiExits;
  }
  SvmApSerialHex (" takes=", Takes);
  SvmApSerialHex (" doorbell=", Seq - Ack);
  SvmApSerialHex (" real=", mSvmApRealForwarded);
  SvmApSerial ("\r\n");
  return TRUE;
}

/**
  The sender halted with the capture still armed: no STARTUP can arrive, so
  close the window by name.  The AP stays parked and the one-CPU pin stands.
**/
VOID
SvmApIcrSenderHalted (
  IN OUT SVM_VMCB  *Vmcb
  )
{
  if (((mSvmApIcrArmedMask & (UINTN)1) != 0) && !mSvmApIcrDone) {
    SvmApIcrMiss (Vmcb, "sender-hlt");
  }
}
