/** @file
  AMD-V (SVM) backend scaffold: VMCB layout, instruction wrappers, feature
  detection and the fail-closed host gate.

  WHY THIS FILE EXISTS
  ====================
  The product of this driver is the instruction emulator (SSE4.1, SSE4.2,
  POPCNT, CRC32, XSAVE, ...), which runs on spilled guest GPR/XMM state and
  knows nothing about VMCS or VMCB.  What is Intel-specific is the *container*
  around it: VMXON/VMLAUNCH, VMCS field access, the exit trampoline and the
  exit-reason dispatch.  This header starts the AMD twin of that container.

  The target parts are K8 rev F (Athlon 64 X2, 2006-2007; AMD-V, no POPCNT,
  no SSE4.x, no NPT, no NRIP, no decode assists) and K10 (Phenom; POPCNT,
  NPT from the first K10 revision that advertises it, still no SSE4.x).

  DESIGN RULES
  ============
    * 4 KiB VMCB at APM Vol. 2 Appendix B offsets.  Every offset this driver
      uses is pinned by a STATIC_ASSERT against the packed structure, so a
      compiler that inserts padding or a future edit that moves a field fails
      the build instead of failing on silicon.
    * The VMCB is ordinary WB memory: field access is a load/store, not an
      instruction.  That is the single biggest structural difference from the
      VMCS and the reason the accessor layer is cheap.
    * The *host* state is not in the VMCB.  VMRUN saves host state into the
      4 KiB page named by MSR VM_HSAVE_PA (0xC0010117) and #VMEXIT reloads it
      from there.  VMCB save-state fields are guest state only.
    * The guest GPRs other than RAX/RSP/RIP are NOT saved by hardware.  The
      exit trampoline must software-swap them; the first-launch scaffold below
      deliberately uses a guest that only touches RAX so it can omit that.
    * SVM has no NRIP and no decode assists on K8/K10.  The VMM must decode
      the intercepted instruction to advance RIP; there is no architectural
      "instruction length" field to read (the VT-x path reads one).
    * The release profiles compile this in: SSE42HV_SVM_LAUNCH is 1 (the
      header #errors on 0); the CPU gate selects SVM on an AuthenticAMD CPU and
      the shipped image carries 8 SVM instructions.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef __SSE42HV_SVM_H__
#define __SSE42HV_SVM_H__

#include <Uefi.h>
#include <Library/BaseLib.h>

//
// The refusal record API: the SHUTDOWN (0x7F) handler records its halt as a
// named refusal, and SvmDisarmDeferredLaunch() (SvmHost.c) disarms the launch
// from the CPU gate's refusal paths.  Svm.c and SvmHost.c both include this
// header, so it must be reachable here too.  The module is flat at build time,
// so the include resolves to the staged Sse42HvRefusal.h next to this file.
//
#include "Sse42HvRefusal.h"

//
// Build policy (SSE42HV_SVM_LAUNCH) lives in one small header so the bring-up
// scripts can rewrite the staged copy instead of
// passing a global -D that would warn in every translation unit that does not
// use it.  See SvmBuildFlags.h.
//
#include "SvmBuildFlags.h"

//
// ---------------------------------------------------------------------------
// Architectural MSRs and bits
// ---------------------------------------------------------------------------
//
#define SVM_MSR_EFER                 0x00000000C0000080ULL
#define SVM_MSR_VM_CR                0x00000000C0010114ULL
#define SVM_MSR_VM_HSAVE_PA          0x00000000C0010117ULL
//
// FS/GS bases are architectural guest state that the VMCB holds in the segment
// records; VMRUN does not preserve the live MSRs for the guest.  A
// capture-and-launch guest must inherit them, or a firmware that uses a
// non-zero base continues on the wrong address.
//
#define SVM_MSR_FS_BASE              0x00000000C0000100ULL
#define SVM_MSR_GS_BASE              0x00000000C0000101ULL

//
// The rest of the MSR surface this backend takes a position on.  The numbers
// are the architecture's, not Intel's: the SVM-only ones below
// (0xC0010114/0xC0010116/0xC0010117) are AMD machine-control MSRs, and they are
// the ones a guest must never touch - VM_HSAVE_PA names the page the CPU writes
// the HOST state into at VMRUN.
//
#define SVM_MSR_SYSENTER_CS          0x0000000000000174ULL
#define SVM_MSR_SYSENTER_ESP         0x0000000000000175ULL
#define SVM_MSR_SYSENTER_EIP         0x0000000000000176ULL
#define SVM_MSR_TSC                  0x0000000000000010ULL
#define SVM_MSR_APIC_BASE            0x000000000000001BULL
#define SVM_MSR_MTRRCAP              0x00000000000000FEULL
#define SVM_MSR_PAT                  0x0000000000000277ULL
#define SVM_MSR_MTRR_PHYSBASE0       0x0000000000000200ULL
#define SVM_MSR_MTRR_FIX64K          0x0000000000000250ULL
#define SVM_MSR_MTRR_FIX16K          0x0000000000000258ULL
#define SVM_MSR_MTRR_FIX4K           0x0000000000000268ULL
#define SVM_MSR_MTRR_DEF_TYPE        0x00000000000002FFULL
#define SVM_MSR_STAR                 0x00000000C0000081ULL
#define SVM_MSR_LSTAR                0x00000000C0000082ULL
#define SVM_MSR_CSTAR                0x00000000C0000083ULL
#define SVM_MSR_FMASK                0x00000000C0000084ULL
#define SVM_MSR_SMM_CTL              0x00000000C0010116ULL
#define SVM_MSR_IGNNE                0x00000000C0010115ULL

//
// MSRPM geometry (APM Vol. 2 Appendix B, "MSR Permissions Map").  The map is
// 8 KiB - two VMCB "pages" worth of table, which is why a VMCB names a base and
// the hardware reads [base, base+0x2000).  Each MSR owns TWO bits: bit 0 = the
// read permission, bit 1 = the write permission, and a SET bit means "intercept
// this access".  The MSR space the map covers is cut into four 2 KiB blocks:
//
//   0x0000 .. 0x07FF   MSRs 0x0000_0000 .. 0x0000_0FFF
//   0x0800 .. 0x0FFF   MSRs 0xC000_0000 .. 0xC000_0FFF
//   0x1000 .. 0x17FF   MSRs 0x0000_1000 .. 0x0000_1FFF
//   0x1800 .. 0x1FFF   MSRs 0xC001_0000 .. 0xC001_0FFF
//
// Anything outside those ranges cannot be intercepted at all: the access
// executes natively.  That is an architectural limit, not a policy choice, and
// it is why every MSR this backend cares about is inside one of the four blocks.
//
#define SVM_MSRPM_SIZE               0x2000
#define SVM_MSRPM_READ               0x1
#define SVM_MSRPM_WRITE              0x2

//
// Verify with the harness's real decoder.  The Bochs tree this project patches
// (cpu/svm.cc, SvmInterceptMSR) maps the ranges LINEARLY - 0x0000..0x1FFF to
// block 0, 0xC000_0000..0xC000_1FFF to block 1, 0xC001_0000..0xC001_1FFF to
// block 2 - which is not the APM's four-block layout: the 0x1000..0x1FFF range
// and the 0xC001_0000 range sit 0x800 bytes earlier in the table, and
// 0xC000_1000..0xC000_1FFF would share the second block on the harness.  The
// encoder therefore programs BOTH placements for the two affected ranges; on
// silicon the harness-shaped bit is a stray intercept on an MSR the part does
// not implement (the handler answers it exactly as the hardware would: #GP(0)),
// and on the harness the APM-shaped bit is inert.  See docs/SVM_DESIGN.md
// section 14.5.
//
#define SVM_MSRPM_BOCHS_SHIFT        0x800

//
// IOPM geometry (APM 15.10.1).  One bit per port, 64 Ki ports = 8 KiB, plus one
// more page so a multi-byte access at the very top of the space stays inside a
// table the hardware is allowed to read: 12 KiB (3 pages).
//
#define SVM_IOPM_SIZE                0x3000
#define SVM_IOPM_PORTS               0x10000
#define SVM_IOPM_BIT_LAST            0x2000

//
// The UART register blocks this backend intercepts and emulates.  Both, not just
// the one the marker uses: a guest that is offered a serial console must get the
// same treatment on either port, and the policy has to be a function of the port,
// not of which test happens to run today.
//
#define SVM_IO_COM1_BASE             0x03F8
#define SVM_IO_COM2_BASE             0x02F8
#define SVM_IO_UART_PORTS            8

//
// How many I/O exits the dispatcher logs in full.  The handler's DEBUG line is
// synchronous on COM2; an unbounded log is slower than the firmware timer
// period and can keep a guest pending-event loop fed (section 15.12).  The
// counters keep counting after the budget; only the line is suppressed.
//
#define SVM_IO_LOG_LIMIT             64

#define SVM_EFER_SVME                BIT12
#define SVM_EFER_LME                 BIT8    ///< long mode enable (guest-writable)
#define SVM_EFER_LMA                 BIT10   ///< long mode active (read-only, = LME & CR0.PG)

#define SVM_VM_CR_LOCK               BIT3
#define SVM_VM_CR_SVMDIS             BIT4
//
// VM_CR.R_INIT (APM Vol. 2 section 15.21.8, p. 558): when set, a pending INIT
// that is taken while SVM is enabled is converted into a guest #SX (vector 30)
// instead of resetting the core.  This is the disposition the AP-start path
// needs: the parked AP already holds the OS's INIT, the VMM knows the SIPI
// vector by then, and the #SX gate is steered at that vector.  Bit 1, not bit
// 4 (bit 4 is SVMDIS); proved against Bochs in the ICR chain model.
//
#define SVM_VM_CR_R_INIT             BIT1

//
// CPUID.80000001H:ECX[2] - SVM present.
// CPUID.8000000AH       - SVM revision/features.  EAX = revision,
//                         EBX = number of address space IDs (NASID),
//                         ECX = reserved on K8/K10, EDX = feature bits.
//
#define SVM_CPUID_EXT1_ECX_SVM       BIT2
#define SVM_CPUID_SVM_REVISION       0x8000000AULL

#define SVM_CPUID_SVM_NPT            BIT0    ///< nested paging
#define SVM_CPUID_SVM_LBR_VIRT       BIT1    ///< LBR virtualization
#define SVM_CPUID_SVM_SVM_LOCK       BIT2    ///< SVM lock (VM_CR.LOCK honoured)
#define SVM_CPUID_SVM_NRIP_SAVE      BIT3    ///< next-RIP saved on VMEXIT
#define SVM_CPUID_SVM_TSC_RATE       BIT4    ///< TSC ratio MSR
#define SVM_CPUID_SVM_VMCB_CLEAN     BIT5    ///< VMCB clean bits
#define SVM_CPUID_SVM_FLUSH_BY_ASID  BIT6    ///< INVLPGA by ASID / flush-by-ASID
#define SVM_CPUID_SVM_DECODE_ASSIST  BIT7    ///< decode assists (NRIPS required)
#define SVM_CPUID_SVM_PAUSE_FILTER   BIT10
#define SVM_CPUID_SVM_PAUSE_THRESH   BIT12
#define SVM_CPUID_SVM_AVIC           BIT13

//
// ---------------------------------------------------------------------------
// VMCB control area (APM Vol. 2, Appendix B).  Offsets are byte offsets in the
// 4 KiB VMCB page.  The first 1 KiB is the control area.
// ---------------------------------------------------------------------------
//
#define SVM_VMCB_CTRL_CR_READ          0x000
#define SVM_VMCB_CTRL_CR_WRITE         0x002
#define SVM_VMCB_CTRL_DR_READ          0x004
#define SVM_VMCB_CTRL_DR_WRITE         0x006
#define SVM_VMCB_CTRL_EXCEPTIONS       0x008
#define SVM_VMCB_CTRL_INTERCEPT        0x00C
#define SVM_VMCB_CTRL_PAUSE_THRESHOLD  0x03C
#define SVM_VMCB_CTRL_PAUSE_COUNT      0x03E
#define SVM_VMCB_CTRL_IOPM_BASE        0x040
#define SVM_VMCB_CTRL_MSRPM_BASE       0x048
#define SVM_VMCB_CTRL_TSC_OFFSET       0x050
#define SVM_VMCB_CTRL_GUEST_ASID       0x058
#define SVM_VMCB_CTRL_TLB_CONTROL      0x05C
#define SVM_VMCB_CTRL_INT_CTL          0x060
#define SVM_VMCB_CTRL_INT_VECTOR       0x064
#define SVM_VMCB_CTRL_INT_STATE        0x068
#define SVM_VMCB_CTRL_EXITCODE         0x070
#define SVM_VMCB_CTRL_EXITINFO1        0x078
#define SVM_VMCB_CTRL_EXITINFO2        0x080
#define SVM_VMCB_CTRL_EXITINTINFO      0x088
#define SVM_VMCB_CTRL_EXITINTINFO_ERR  0x08C
#define SVM_VMCB_CTRL_NESTED_CTL       0x090
#define SVM_VMCB_CTRL_EVENTINJ         0x0A8
#define SVM_VMCB_CTRL_EVENTINJ_ERR     0x0AC

//
// EVENTINJ encoding (APM Vol. 2 Figure 15-5 / Table 15-11): V is bit 31, TYPE
// is bits 10:8.  Type 2 is NMI and its VECTOR field is ignored; type 0 is an
// external/virtual interrupt and type 3 an exception.  The NMI doorbell uses
// type 2 to forward a real NMI to the guest after the intercepted physical one
// has been taken in the host.
//
#define SVM_EVENTINJ_VALID             BIT31
#define SVM_EVENTINJ_TYPE_INTR         (0u << 8)
#define SVM_EVENTINJ_TYPE_NMI          (2u << 8)
#define SVM_EVENTINJ_TYPE_EXCEPTION    (3u << 8)
#define SVM_VMCB_CTRL_NESTED_CR3       0x0B0
#define SVM_VMCB_CTRL_LBR_CTL          0x0B8
#define SVM_VMCB_CTRL_VMCB_CLEAN       0x0C0

//
// Save-state area: segment block at 0x400, then control registers.  Each
// segment is 16 bytes: selector(2), attributes(2), limit(4), base(8).  GDTR,
// LDTR, IDTR and TR use the same record even where selector/attributes are
// architecturally reserved.
//
#define SVM_VMCB_SAVE_ES               0x400
#define SVM_VMCB_SAVE_CS               0x410
#define SVM_VMCB_SAVE_SS               0x420
#define SVM_VMCB_SAVE_DS               0x430
#define SVM_VMCB_SAVE_FS               0x440
#define SVM_VMCB_SAVE_GS               0x450
#define SVM_VMCB_SAVE_GDTR             0x460
#define SVM_VMCB_SAVE_LDTR             0x470
#define SVM_VMCB_SAVE_IDTR             0x480
#define SVM_VMCB_SAVE_TR               0x490
#define SVM_VMCB_SAVE_CPL              0x4CB
#define SVM_VMCB_SAVE_EFER             0x4D0
#define SVM_VMCB_SAVE_CR4              0x548
#define SVM_VMCB_SAVE_CR3              0x550
#define SVM_VMCB_SAVE_CR0              0x558
#define SVM_VMCB_SAVE_DR7              0x560
#define SVM_VMCB_SAVE_DR6              0x568
#define SVM_VMCB_SAVE_RFLAGS           0x570
#define SVM_VMCB_SAVE_RIP              0x578
#define SVM_VMCB_SAVE_RSP              0x5D8
#define SVM_VMCB_SAVE_RAX              0x5F8
#define SVM_VMCB_SAVE_STAR             0x600
#define SVM_VMCB_SAVE_LSTAR            0x608
#define SVM_VMCB_SAVE_CSTAR            0x610
#define SVM_VMCB_SAVE_FMASK            0x618
#define SVM_VMCB_SAVE_KERNEL_GS_BASE   0x620
#define SVM_VMCB_SAVE_SYSENTER_CS      0x628
#define SVM_VMCB_SAVE_SYSENTER_ESP     0x630
#define SVM_VMCB_SAVE_SYSENTER_EIP     0x638
#define SVM_VMCB_SAVE_CR2              0x640
#define SVM_VMCB_SAVE_PAT              0x668
#define SVM_VMCB_SAVE_DBGCTL           0x670

//
// Guest GPR slots in the save area.  Only RAX is saved/loaded by VMRUN; the
// others are written by the exit trampoline (software GPR swap).  K8/K10 use
// the low 32-bit guest GPRs, but the VMCB reserves 64 bits each.
//
#define SVM_VMCB_SAVE_RCX              0x708
#define SVM_VMCB_SAVE_RDX              0x710
#define SVM_VMCB_SAVE_RBX              0x718
#define SVM_VMCB_SAVE_RBP              0x728
#define SVM_VMCB_SAVE_RSI              0x730
#define SVM_VMCB_SAVE_RDI              0x738
#define SVM_VMCB_SAVE_R8               0x740
#define SVM_VMCB_SAVE_R9               0x748
#define SVM_VMCB_SAVE_R10              0x750
#define SVM_VMCB_SAVE_R11              0x758
#define SVM_VMCB_SAVE_R12              0x760
#define SVM_VMCB_SAVE_R13              0x768
#define SVM_VMCB_SAVE_R14              0x770
#define SVM_VMCB_SAVE_R15              0x778

#define SVM_VMCB_SIZE                  0x1000

//
// ---------------------------------------------------------------------------
// VMCB structures.  Packed so the architectural offsets are the field
// offsets; every offset used by the driver is then STATIC_ASSERTed.  The
// trailing reserved arrays are not decoration: the VMCB is one 4 KiB page and
// the type must describe exactly that page.
// ---------------------------------------------------------------------------
//
#pragma pack(1)

typedef struct {
  UINT16  Selector;
  UINT16  Attrib;
  UINT32  Limit;
  UINT64  Base;
} SVM_SEGMENT;

typedef struct {
  UINT16  InterceptCrRead;          ///< 0x000 CR0-CR15 read intercepts
  UINT16  InterceptCrWrite;         ///< 0x002 CR0-CR15 write intercepts
  UINT16  InterceptDrRead;          ///< 0x004 DR0-DR15 read intercepts
  UINT16  InterceptDrWrite;         ///< 0x006 DR0-DR15 write intercepts
  UINT32  InterceptExceptions;      ///< 0x008 exception-vector intercepts
  UINT64  Intercept;                ///< 0x00C-0x013: APM words 00Ch (v3) + 010h (v4)
  UINT8   Reserved1[0x28];          ///< 0x014-0x03B (APM word 014h/v5 is unused here)
  UINT16  PauseFilterThreshold;     ///< 0x03C
  UINT16  PauseFilterCount;         ///< 0x03E
  UINT64  IopmBasePa;               ///< 0x040 physical address of the I/O bitmap
  UINT64  MsrpmBasePa;              ///< 0x048 physical address of the MSR bitmap
  UINT64  TscOffset;                ///< 0x050
  UINT32  GuestAsid;                ///< 0x058 (0 = host ASID, illegal for a guest)
  UINT8   TlbControl;               ///< 0x05C
  UINT8   Reserved2[3];             ///< 0x05D-0x05F
  UINT32  IntCtl;                   ///< 0x060 V_TPR/V_IRQ/V_INTR_PRIO/V_IGN_TPR/V_INTR_MASKING
  UINT32  IntVector;                ///< 0x064
  UINT32  IntState;                 ///< 0x068 interrupt shadow
  UINT8   Reserved3[4];             ///< 0x06C-0x06F
  UINT64  ExitCode;                 ///< 0x070 SVM EXITCODE (written by hardware)
  UINT64  ExitInfo1;                ///< 0x078
  UINT64  ExitInfo2;                ///< 0x080
  UINT32  ExitIntInfo;              ///< 0x088
  UINT32  ExitIntInfoErrorCode;     ///< 0x08C
  UINT64  NestedCtl;                ///< 0x090 bit 0 = nested paging enable
  UINT8   Reserved4[0x10];          ///< 0x098-0x0A7
  UINT32  EventInj;                 ///< 0x0A8
  UINT32  EventInjErrorCode;        ///< 0x0AC
  UINT64  NestedCr3;                ///< 0x0B0
  UINT64  LbrCtl;                   ///< 0x0B8
  UINT32  VmcbCleanBits;            ///< 0x0C0
  UINT8   Reserved5[0x400 - 0x0C4]; ///< 0x0C4-0x3FF
} SVM_VMCB_CONTROL_AREA;

typedef struct {
  SVM_SEGMENT Es;                   ///< 0x400
  SVM_SEGMENT Cs;                   ///< 0x410
  SVM_SEGMENT Ss;                   ///< 0x420
  SVM_SEGMENT Ds;                   ///< 0x430
  SVM_SEGMENT Fs;                   ///< 0x440
  SVM_SEGMENT Gs;                   ///< 0x450
  SVM_SEGMENT Gdtr;                 ///< 0x460 (selector/attrib reserved)
  SVM_SEGMENT Ldtr;                 ///< 0x470
  SVM_SEGMENT Idtr;                 ///< 0x480 (selector/attrib reserved)
  SVM_SEGMENT Tr;                   ///< 0x490
  UINT8   Reserved1[0x2B];          ///< 0x4A0-0x4CA
  UINT8   Cpl;                      ///< 0x4CB
  UINT8   Reserved2[4];             ///< 0x4CC-0x4CF
  UINT64  Efer;                     ///< 0x4D0
  UINT8   Reserved3[0x70];          ///< 0x4D8-0x547
  UINT64  Cr4;                      ///< 0x548
  UINT64  Cr3;                      ///< 0x550
  UINT64  Cr0;                      ///< 0x558
  UINT64  Dr7;                      ///< 0x560
  UINT64  Dr6;                      ///< 0x568
  UINT64  Rflags;                   ///< 0x570
  UINT64  Rip;                      ///< 0x578
  UINT8   Reserved4[0x58];          ///< 0x580-0x5D7
  UINT64  Rsp;                      ///< 0x5D8
  UINT8   Reserved5[0x18];          ///< 0x5E0-0x5F7
  UINT64  Rax;                      ///< 0x5F8
  UINT64  Star;                     ///< 0x600
  UINT64  Lstar;                    ///< 0x608
  UINT64  Cstar;                    ///< 0x610
  UINT64  Fmask;                    ///< 0x618
  UINT64  KernelGsBase;             ///< 0x620
  UINT64  SysenterCs;               ///< 0x628
  UINT64  SysenterEsp;              ///< 0x630
  UINT64  SysenterEip;              ///< 0x638
  UINT64  Cr2;                      ///< 0x640
  UINT8   Reserved6[0x20];          ///< 0x648-0x667
  UINT64  Pat;                      ///< 0x668
  UINT64  DbgCtl;                   ///< 0x670
  UINT64  BrFrom;                   ///< 0x678
  UINT64  BrTo;                     ///< 0x680
  UINT64  LastExcepFrom;            ///< 0x688
  UINT64  LastExcepTo;              ///< 0x690
  UINT8   Reserved7[0x708 - 0x698]; ///< 0x698-0x707
  UINT64  Rcx;                      ///< 0x708 (software GPR swap slot)
  UINT64  Rdx;                      ///< 0x710
  UINT64  Rbx;                      ///< 0x718
  UINT8   Reserved8[0x728 - 0x720]; ///< 0x720-0x727
  UINT64  Rbp;                      ///< 0x728
  UINT64  Rsi;                      ///< 0x730
  UINT64  Rdi;                      ///< 0x738
  UINT64  R8;                       ///< 0x740
  UINT64  R9;                       ///< 0x748
  UINT64  R10;                      ///< 0x750
  UINT64  R11;                      ///< 0x758
  UINT64  R12;                      ///< 0x760
  UINT64  R13;                      ///< 0x768
  UINT64  R14;                      ///< 0x770
  UINT64  R15;                      ///< 0x778
  UINT8   Reserved9[0x800 - 0x780]; ///< 0x780-0x7FF
} SVM_VMCB_SAVE_AREA;

typedef struct {
  SVM_VMCB_CONTROL_AREA Control;    ///< 0x000-0x3FF
  SVM_VMCB_SAVE_AREA    Save;       ///< 0x400-0x7FF
  UINT8                 Reserved[0x800]; ///< 0x800-0xFFF (rest of the page)
} SVM_VMCB;

#pragma pack()

//
// C11 static_assert requires a message; this wrapper stringifies the expression
// so the diagnostic names the offset that moved.
//
#define SVM_STATIC_ASSERT(Expr)  STATIC_ASSERT (Expr, #Expr)

//
// The offsets above are the contract.  Every field this driver touches is
// pinned; a layout mistake fails here, not on a K8.
//
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.InterceptCrRead)       == SVM_VMCB_CTRL_CR_READ);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.InterceptCrWrite)      == SVM_VMCB_CTRL_CR_WRITE);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.InterceptDrRead)       == SVM_VMCB_CTRL_DR_READ);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.InterceptDrWrite)      == SVM_VMCB_CTRL_DR_WRITE);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.InterceptExceptions)   == SVM_VMCB_CTRL_EXCEPTIONS);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.Intercept)             == SVM_VMCB_CTRL_INTERCEPT);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.PauseFilterThreshold)  == SVM_VMCB_CTRL_PAUSE_THRESHOLD);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.PauseFilterCount)      == SVM_VMCB_CTRL_PAUSE_COUNT);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.IopmBasePa)            == SVM_VMCB_CTRL_IOPM_BASE);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.MsrpmBasePa)           == SVM_VMCB_CTRL_MSRPM_BASE);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.TscOffset)             == SVM_VMCB_CTRL_TSC_OFFSET);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.GuestAsid)             == SVM_VMCB_CTRL_GUEST_ASID);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.TlbControl)            == SVM_VMCB_CTRL_TLB_CONTROL);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.IntCtl)                == SVM_VMCB_CTRL_INT_CTL);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.IntVector)             == SVM_VMCB_CTRL_INT_VECTOR);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.IntState)              == SVM_VMCB_CTRL_INT_STATE);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.ExitCode)              == SVM_VMCB_CTRL_EXITCODE);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.ExitInfo1)             == SVM_VMCB_CTRL_EXITINFO1);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.ExitInfo2)             == SVM_VMCB_CTRL_EXITINFO2);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.ExitIntInfo)           == SVM_VMCB_CTRL_EXITINTINFO);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.ExitIntInfoErrorCode)  == SVM_VMCB_CTRL_EXITINTINFO_ERR);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.NestedCtl)             == SVM_VMCB_CTRL_NESTED_CTL);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.EventInj)              == SVM_VMCB_CTRL_EVENTINJ);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.EventInjErrorCode)     == SVM_VMCB_CTRL_EVENTINJ_ERR);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.NestedCr3)             == SVM_VMCB_CTRL_NESTED_CR3);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.LbrCtl)                == SVM_VMCB_CTRL_LBR_CTL);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Control.VmcbCleanBits)         == SVM_VMCB_CTRL_VMCB_CLEAN);
SVM_STATIC_ASSERT (sizeof (SVM_VMCB_CONTROL_AREA)                      == 0x400);

SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Es)                       == SVM_VMCB_SAVE_ES);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Cs)                       == SVM_VMCB_SAVE_CS);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Ss)                       == SVM_VMCB_SAVE_SS);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Ds)                       == SVM_VMCB_SAVE_DS);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Fs)                       == SVM_VMCB_SAVE_FS);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Gs)                       == SVM_VMCB_SAVE_GS);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Gdtr)                     == SVM_VMCB_SAVE_GDTR);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Ldtr)                     == SVM_VMCB_SAVE_LDTR);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Idtr)                     == SVM_VMCB_SAVE_IDTR);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Tr)                       == SVM_VMCB_SAVE_TR);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Cpl)                      == SVM_VMCB_SAVE_CPL);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Efer)                     == SVM_VMCB_SAVE_EFER);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Cr4)                      == SVM_VMCB_SAVE_CR4);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Cr3)                      == SVM_VMCB_SAVE_CR3);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Cr0)                      == SVM_VMCB_SAVE_CR0);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Dr7)                      == SVM_VMCB_SAVE_DR7);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Dr6)                      == SVM_VMCB_SAVE_DR6);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Rflags)                   == SVM_VMCB_SAVE_RFLAGS);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Rip)                      == SVM_VMCB_SAVE_RIP);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Rsp)                      == SVM_VMCB_SAVE_RSP);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Rax)                      == SVM_VMCB_SAVE_RAX);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Star)                     == SVM_VMCB_SAVE_STAR);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Lstar)                    == SVM_VMCB_SAVE_LSTAR);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Cstar)                    == SVM_VMCB_SAVE_CSTAR);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Fmask)                    == SVM_VMCB_SAVE_FMASK);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.KernelGsBase)             == SVM_VMCB_SAVE_KERNEL_GS_BASE);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.SysenterCs)               == SVM_VMCB_SAVE_SYSENTER_CS);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.SysenterEsp)              == SVM_VMCB_SAVE_SYSENTER_ESP);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.SysenterEip)              == SVM_VMCB_SAVE_SYSENTER_EIP);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Cr2)                      == SVM_VMCB_SAVE_CR2);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Pat)                      == SVM_VMCB_SAVE_PAT);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.DbgCtl)                   == SVM_VMCB_SAVE_DBGCTL);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Rcx)                      == SVM_VMCB_SAVE_RCX);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Rdx)                      == SVM_VMCB_SAVE_RDX);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Rbx)                      == SVM_VMCB_SAVE_RBX);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Rbp)                      == SVM_VMCB_SAVE_RBP);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Rsi)                      == SVM_VMCB_SAVE_RSI);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.Rdi)                      == SVM_VMCB_SAVE_RDI);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.R8)                       == SVM_VMCB_SAVE_R8);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.R9)                       == SVM_VMCB_SAVE_R9);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.R10)                      == SVM_VMCB_SAVE_R10);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.R11)                      == SVM_VMCB_SAVE_R11);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.R12)                      == SVM_VMCB_SAVE_R12);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.R13)                      == SVM_VMCB_SAVE_R13);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.R14)                      == SVM_VMCB_SAVE_R14);
SVM_STATIC_ASSERT (OFFSET_OF (SVM_VMCB, Save.R15)                      == SVM_VMCB_SAVE_R15);
SVM_STATIC_ASSERT (sizeof (SVM_VMCB_SAVE_AREA)                         == 0x400);
SVM_STATIC_ASSERT (sizeof (SVM_VMCB)                                   == SVM_VMCB_SIZE);

//
// ---------------------------------------------------------------------------
// Intercept bits.
//
// The 64-bit Intercept field at VMCB offset 00Ch covers two architectural
// 32-bit intercept words: field bits 0-31 are offset 00Ch (APM vector 3),
// bits 32-63 are offset 010h (APM vector 4).  A third word follows at 014h
// (APM vector 5); this driver defines nothing in it.  Do not call the halves
// "vector 1" and "vector 2": the APM's vector numbers are 3, 4 and 5, and the
// old shorthand collided with them.  The APM table for these words is
// Table B-1 (Table C-1 in the Pacifica 33047 reference manual); APM Table B-4
// is the SEV-ES VMSA save layout, not a VMCB control-area table.
//
// The list below is a subset, not an enumeration.  It is the APM 24593
// Rev 3.32 (October 2019) naming up to RDPRU (010h bit 14), and it
// deliberately omits that revision's EFER-write trap (010h bit 15), its
// CR0-CR15 write traps (010h bits 16-31) and MCOMMIT (014h bit 3), plus
// everything later revisions added in 014h.  Those bits are absent here
// because this driver does not use them, not because the architecture lacks
// them: absence from this list is not evidence of absence from the CPU.
// ---------------------------------------------------------------------------
//
#define SVM_INTERCEPT_INTR            BIT0
#define SVM_INTERCEPT_NMI             BIT1
#define SVM_INTERCEPT_SMI             BIT2
#define SVM_INTERCEPT_INIT            BIT3
#define SVM_INTERCEPT_VINTR           BIT4
#define SVM_INTERCEPT_CR0_SEL_WRITE   BIT5
#define SVM_INTERCEPT_IDTR_READ       BIT6
#define SVM_INTERCEPT_GDTR_READ       BIT7
#define SVM_INTERCEPT_LDTR_READ       BIT8
#define SVM_INTERCEPT_TR_READ         BIT9
#define SVM_INTERCEPT_IDTR_WRITE      BIT10
#define SVM_INTERCEPT_GDTR_WRITE      BIT11
#define SVM_INTERCEPT_LDTR_WRITE      BIT12
#define SVM_INTERCEPT_TR_WRITE        BIT13
#define SVM_INTERCEPT_RDTSC           BIT14
#define SVM_INTERCEPT_RDPMC           BIT15
#define SVM_INTERCEPT_PUSHF           BIT16
#define SVM_INTERCEPT_POPF            BIT17
#define SVM_INTERCEPT_CPUID           BIT18
#define SVM_INTERCEPT_RSM             BIT19
#define SVM_INTERCEPT_IRET            BIT20
#define SVM_INTERCEPT_SOFTINT         BIT21
#define SVM_INTERCEPT_INVD            BIT22
#define SVM_INTERCEPT_PAUSE           BIT23
#define SVM_INTERCEPT_HLT             BIT24
#define SVM_INTERCEPT_INVLPG          BIT25
#define SVM_INTERCEPT_INVLPGA         BIT26
#define SVM_INTERCEPT_IO              BIT27
#define SVM_INTERCEPT_MSR             BIT28
#define SVM_INTERCEPT_TASK_SWITCH     BIT29
#define SVM_INTERCEPT_FERR_FREEZE     BIT30
#define SVM_INTERCEPT_SHUTDOWN        BIT31
#define SVM_INTERCEPT_VMRUN           BIT32
#define SVM_INTERCEPT_VMMCALL         BIT33
#define SVM_INTERCEPT_VMLOAD          BIT34
#define SVM_INTERCEPT_VMSAVE          BIT35
#define SVM_INTERCEPT_STGI            BIT36
#define SVM_INTERCEPT_CLGI            BIT37
#define SVM_INTERCEPT_SKINIT          BIT38
#define SVM_INTERCEPT_RDTSCP          BIT39
#define SVM_INTERCEPT_ICEBP           BIT40
#define SVM_INTERCEPT_WBINVD          BIT41
#define SVM_INTERCEPT_MONITOR         BIT42
#define SVM_INTERCEPT_MWAIT           BIT43
#define SVM_INTERCEPT_MWAIT_ARMED     BIT44
#define SVM_INTERCEPT_XSETBV          BIT45
#define SVM_INTERCEPT_RDPRU           BIT46

//
// ---------------------------------------------------------------------------
// EXITCODE values (APM Vol. 2 Appendix C).  These are not VMX exit reasons:
// the numbering is different and the set is different, so the dispatcher
// table is rewritten rather than translated.
//
// The instruction-intercept codes are a bit offset, not an arbitrary table:
// 060h + bit for 00Ch, 080h + bit for 010h, 0A0h + bit for 014h.  So
// 0x06E = 00Ch bit 14 (RDTSC), 0x06F = bit 15 (RDPMC) and 0x076 = bit 22
// (INVD).  0x076 is VMEXIT_INVD; there is no VMEXIT_STARTUP.
// ---------------------------------------------------------------------------
//
#define SVM_EXIT_CR0_READ             0x000
#define SVM_EXIT_CR3_READ             0x003
#define SVM_EXIT_CR4_READ             0x004
#define SVM_EXIT_CR8_READ             0x008
#define SVM_EXIT_CR0_WRITE            0x010
#define SVM_EXIT_CR3_WRITE            0x013
#define SVM_EXIT_CR4_WRITE            0x014
#define SVM_EXIT_CR8_WRITE            0x018
#define SVM_EXIT_DR0_READ             0x020
#define SVM_EXIT_DR7_READ             0x027
#define SVM_EXIT_DR0_WRITE            0x030
#define SVM_EXIT_DR7_WRITE            0x037
#define SVM_EXIT_EXCEPTION_BASE       0x040
#define SVM_EXIT_INTR                 0x060
#define SVM_EXIT_NMI                  0x061
#define SVM_EXIT_SMI                  0x062
#define SVM_EXIT_INIT                 0x063
#define SVM_EXIT_VINTR                0x064
#define SVM_EXIT_CR0_SEL_WRITE        0x065
#define SVM_EXIT_RDTSC                0x06E
#define SVM_EXIT_RDPMC                0x06F
#define SVM_EXIT_PUSHF                0x070
#define SVM_EXIT_POPF                 0x071
#define SVM_EXIT_CPUID                0x072
#define SVM_EXIT_RSM                  0x073
#define SVM_EXIT_IRET                 0x074
#define SVM_EXIT_SWINT                0x075
#define SVM_EXIT_INVD                 0x076
#define SVM_EXIT_PAUSE                0x077
#define SVM_EXIT_HLT                  0x078
#define SVM_EXIT_INVLPG               0x079
#define SVM_EXIT_INVLPGA              0x07A
#define SVM_EXIT_IOIO                 0x07B
#define SVM_EXIT_MSR                  0x07C
#define SVM_EXIT_TASK_SWITCH          0x07D
#define SVM_EXIT_SHUTDOWN             0x07F
#define SVM_EXIT_VMRUN                0x080
#define SVM_EXIT_VMMCALL              0x081
#define SVM_EXIT_VMLOAD               0x082
#define SVM_EXIT_VMSAVE               0x083
#define SVM_EXIT_STGI                 0x084
#define SVM_EXIT_CLGI                 0x085
#define SVM_EXIT_SKINIT               0x086
#define SVM_EXIT_RDTSCP               0x087
#define SVM_EXIT_WBINVD               0x089
#define SVM_EXIT_MONITOR              0x08A
#define SVM_EXIT_MWAIT                0x08B
#define SVM_EXIT_XSETBV               0x08D
#define SVM_EXIT_NPF                  0x400
#define SVM_EXIT_INVALID              ((UINT64)(INT64)-1)

//
// ---------------------------------------------------------------------------
// Segment attributes.  The 16-bit VMCB attribute word is the x86 descriptor
// access byte in bits 7:0 and the flags nibble (G/D/B/L/AVL) in bits 11:8.
// The values below are the flat 32-bit and 64-bit protected-mode segments the
// first launch and (later) the boot trampoline use.
// ---------------------------------------------------------------------------
//
#define SVM_SEG_ATTR_ACCESS(TypeSdplpe)   ((UINT16)(TypeSdplpe))
#define SVM_SEG_ATTR_FLAGS(G, D, L, Avl)  \
  ((UINT16)(((G) ? 0x800 : 0) | ((D) ? 0x400 : 0) | ((L) ? 0x200 : 0) | ((Avl) ? 0x100 : 0)))

#define SVM_SEG_ATTR_CODE32               (0x009B | 0x0400 | 0x0800)  /* P,S,code,ER,A; D=1,G=1 */
#define SVM_SEG_ATTR_DATA32               (0x0093 | 0x0400 | 0x0800)  /* P,S,data,RW,A; D=1,G=1 */
#define SVM_SEG_ATTR_CODE64               (0x009B | 0x0200)           /* P,S,code,ER,A; L=1 */

//
// ---------------------------------------------------------------------------
// Feature detection and the fail-closed gate
// ---------------------------------------------------------------------------
//
typedef struct {
  //
  // Raw CPUID.0 vendor and CPUID.1 signature.
  //
  BOOLEAN   AmdVendor;
  UINT32    MaxBasicLeaf;
  UINT32    MaxExtLeaf;
  UINT32    Family;
  UINT32    Model;
  UINT32    Stepping;
  BOOLEAN   LongMode;             ///< CPUID.80000001H:EDX[29]
  BOOLEAN   HasSse42;             ///< CPUID.1H:ECX[20]

  //
  // CPUID.80000001H:ECX[2] and CPUID.8000000AH.
  //
  BOOLEAN   Svm;                  ///< CPUID.80000001H:ECX[2]
  UINT32    SvmRevision;          ///< CPUID.8000000AH:EAX
  UINT32    Nasid;                ///< CPUID.8000000AH:EBX
  UINT32    SvmFeaturesEcx;       ///< CPUID.8000000AH:ECX
  UINT32    SvmFeaturesEdx;       ///< CPUID.8000000AH:EDX
  BOOLEAN   HasNpt;               ///< EDX[0]
  BOOLEAN   HasLbrVirt;           ///< EDX[1]
  BOOLEAN   HasSvmLock;           ///< EDX[2]
  BOOLEAN   HasNripSave;          ///< EDX[3]
  BOOLEAN   HasTscRateMsr;        ///< EDX[4]
  BOOLEAN   HasVmcbCleanBits;     ///< EDX[5]
  BOOLEAN   HasFlushByAsid;       ///< EDX[6]
  BOOLEAN   HasDecodeAssists;     ///< EDX[7]
  BOOLEAN   HasPauseFilter;       ///< EDX[10]
  BOOLEAN   HasAvic;              ///< EDX[13]

  //
  // Architectural state that decides whether SVM can be turned on at all.
  //
  UINT64    VmCr;                 ///< MSR 0xC0010114
  BOOLEAN   VmCrSvmdIs;           ///< VM_CR.SVMDIS: firmware disabled AMD-V
  BOOLEAN   VmCrLocked;           ///< VM_CR.LOCK
  UINT64    Efer;                 ///< MSR 0xC0000080 as read
  BOOLEAN   EferSvme;             ///< EFER.SVME already set
} SVM_HOST_INFO;

//
// Why the gate will not use this CPU.  Ordered from "not this vendor" to
// "usable hardware"; each reason has a distinct name in the boot log and in
// the refusal record, because "no virtualization at all" and "SVM present but
// this build has no backend" are completely different support calls.
//
typedef enum {
  SvmSupportNotAmd = 0,           ///< vendor is not AuthenticAMD
  SvmSupportNoLongMode,           ///< no x86-64: cannot run the root code
  SvmSupportNoSvmCpuid,           ///< CPUID.80000001H:ECX[2] = 0
  SvmSupportFirmwareDisabled,     ///< SVM bit set, but VM_CR.SVMDIS = 1
  SvmSupportUsable                ///< architecturally usable
} SVM_SUPPORT_VERDICT;

//
// Result of the minimal VMRUN bring-up test (SSE42HV_SVM_LAUNCH only).  It is
// deliberately a value record: the caller logs it and the refusal record can
// carry the same numbers.
//
typedef struct {
  BOOLEAN       Attempted;
  EFI_STATUS    Status;
  BOOLEAN       SvmEnabled;
  UINT64        SavedEfer;
  UINT32        ExitCount;
  UINT64        FirstExitCode;
  UINT64        FirstExitRip;
  UINT64        SecondExitCode;
  UINT64        SecondExitRip;
  UINT64        UnexpectedExitCode;
  UINT64        GuestRaxAtFirstExit;
  //
  // Phase 3 diagnostics: the CPUID length decode (now done by the real
  // decoder) and a direct one-byte fetch through the same guest-paging path,
  // so a failure names which of the two broke.
  //
  EFI_STATUS    ProbeStatus;
  UINT8         ProbeByte;
  EFI_STATUS    DecodeStatus;
  UINT8         DecodeLength;
  UINT8         DecodeBytes[2];
  //
  // Section 17.1: the receiver-side real-mode shape an AP needs at its SIPI
  // vector.  A second VMCB with CR0 = 0x10 (PE=0, PG=0), 16-bit CS at the code
  // page and a HLT intercept.  There is no identity map and no CR shadowing;
  // this is a test of the VMCB, not an AP launch.
  //
  BOOLEAN       RealModeOk;
  UINT64        RealModeExitCode;
  UINT64        RealModeExitRip;
  UINT64        RealModeRax;
  UINT64        RealModeCr0;
  UINT64        RealModeCsBase;
  BOOLEAN       RealModeEferSvme;
} SVM_LAUNCH_RESULT;

//
// ---------------------------------------------------------------------------
// Phase 2: the per-CPU context, the exit trampoline, and M2 (the first
// emulated instruction on the AMD backend).
// ---------------------------------------------------------------------------
//
// One below-4-GiB block per logical CPU, laid out in pages.  Below 4 GiB
// matters twice: the M2 guest runs 32-bit protected mode with CS.base = 0, so
// its RIP *is* a physical address, and the IOPM/MSRPM base fields are subject
// to the 36-bit physical-address limit this CPU generation supports.
//
#define SVM_MAX_VCPU             64
#define SVM_VCPU_BLOCK_PAGES     24
#define SVM_VCPU_VMCB_PAGE       0
#define SVM_VCPU_HSAVE_PAGE      1
#define SVM_VCPU_IOPM_PAGE       2   ///< 3 pages (12 KiB + 3 bits)
#define SVM_VCPU_MSRPM_PAGE      5   ///< 2 pages (8 KiB, 2 bits per MSR)
#define SVM_VCPU_CODE_PAGE       7
#define SVM_VCPU_DATA_PAGE       8
#define SVM_VCPU_STACK_PAGE      9
//
// Phase 3 additions.  The M3a guest runs with 32-bit PAE paging on, so the
// guest's own page tables (PDPT -> PD -> PT) live in pages it can be pointed
// at, and two more pages hold a deliberately non-identity-mapped frame and a
// guest IDT.
//
#define SVM_VCPU_PDPT_PAGE       10  ///< 32-byte PAE PDPT (CR3 points here)
#define SVM_VCPU_PD_PAGE         11  ///< one page-directory page
#define SVM_VCPU_PT_PAGE         12  ///< one page table (512 x 4 KiB)
#define SVM_VCPU_DECOY_PAGE      13  ///< X's frame if the host CR3 were used
#define SVM_VCPU_IDT_PAGE        14  ///< the injection guest's own IDT (2 KiB)
#define SVM_VCPU_SPARE_PAGE      15
//
// Phase 5c: the deferred launch's HOST stack.  VMRUN does not take a host RSP
// operand and #VMEXIT does not switch stacks: the host stack is simply
// whatever RSP is when VMRUN executes, and the exit returns to it.  VT-x has
// VMCS_HOST_RSP, so its host stack is a field; SVM has to arrange the stack
// *before* the instruction.  The launch trampoline therefore switches to this
// per-CPU range before it builds its resume frame, so the guest - whose RSP is
// the caller's - can never overwrite that frame.
//
// 32 KiB per CPU, the VT-x host-stack size (VMX_HOST_STACK_SIZE): the exit
// path runs C (CPUID, I/O, MSR and HLT handlers, including DEBUG printing), not
// a handful of instructions, and the observed UEFI call depth is several KiB.
// 8 pages are cheap in a block that is already runtime-typed and below 4 GiB.
// The top 0x100 bytes are left unused, like the VT-x slot: RSP starts at
// top - 0x100, so a frame can never sit exactly at the top edge.  The range is
// page aligned inside the block, and the block is forced below 4 GiB, so the
// identity PML4 (0..4 GiB) maps it.
//
#define SVM_VCPU_HOST_STACK_PAGE  16
#define SVM_VCPU_HOST_STACK_PAGES 8
#define SVM_VCPU_HOST_STACK_SIZE  (SVM_VCPU_HOST_STACK_PAGES * EFI_PAGE_SIZE)
#define SVM_VCPU_HOST_STACK_GUARD 0x100
#define SVM_VCPU_HOST_STACK_TOP   (SVM_VCPU_HOST_STACK_SIZE - SVM_VCPU_HOST_STACK_GUARD)

//
// M2 guest: the values and the encoding.
//
//   mov ecx, 0x12345678          ; the POPCNT source
//   popcnt eax, ecx              ; F3 0F B8 C1 - not in a K8's CPUID -> #UD
//   mov [Data+0], eax            ; the guest's own record of the result
//   mov eax, 0x9ABCDEF0          ; the CRC32 seed
//   mov edx, 0x11223344          ; the CRC32 data
//   crc32 eax, edx               ; F2 0F 38 F1 C2 - also absent -> #UD
//   mov [Data+4], eax
//   ... compare both results in the guest itself, no branches ...
//   mov [Data+8], verdict        ; 1 = both architecturally correct
//   hlt                          ; intercepted, ends the run
//
// The expected values are independent of the emulator: the bit count of
// 0x12345678 is 13, and CRC32C (Castagnoli, reflected 0x82F63B78) over the
// four little-endian bytes of 0x11223344 starting from the seed 0x9ABCDEF0 is
// 0x92A950E4 (computed with a reference implementation; see
// docs/SVM_DESIGN.md section 11).
//
#define SVM_M2_POPCNT_SOURCE     0x12345678u
#define SVM_M2_POPCNT_EXPECTED   13u
#define SVM_M2_CRC32_SEED        0x9ABCDEF0u
#define SVM_M2_CRC32_DATA        0x11223344u
#define SVM_M2_CRC32_EXPECTED    0x92A950E4u

#define SVM_M2_DATA_RESULT0      0   ///< POPCNT result, guest-visible
#define SVM_M2_DATA_RESULT1      4   ///< CRC32 result, guest-visible
#define SVM_M2_DATA_VERDICT      8   ///< 1 = both correct, 0 = the guest disagreed
#define SVM_M2_DATA_SCRATCH      12

//
// What the trampoline publishes into the relocated image copy.  Everything the
// exit path needs that is *not* an image-relative address: the VMCB and HSAVE
// pages live in the runtime arena, so only their physical addresses are
// absolute.  The software GPR/XMM file (gGuest[]) and this array are ordinary
// image data and are therefore present in both copies at the same offset - a
// scalar published here must never be re-derived from a pointer.
//
typedef struct {
  UINT64  VmcbPhysical;
  UINT64  HsavedPhysical;
  UINT64  IopmPhysical;
  UINT64  MsrpmPhysical;
  UINT64  CodePhysical;
  UINT64  DataPhysical;
  UINT32  Active;
  UINT32  CpuIndex;
} SVM_VCPU_PUBLISHED;

typedef struct {
  SVM_VCPU_PUBLISHED  Published;   ///< mirrored by SvmPublishVcpu()
  VOID                *Block;
  UINT8               *HostStack;    ///< phase 5c: per-CPU launch host stack VA
  UINT8               *HostStackTop; ///< RSP the launch trampoline switches to
  SVM_VMCB            *Vmcb;       ///< VA of Published.VmcbPhysical
  UINT8               *Hsaved;     ///< VA of Published.HsavedPhysical
  UINT8               *Code;
  UINT8               *Data;
  UINT8               *Idt;        ///< phase 3: the injection guest's IDT page
  UINT8               *Decoy;      ///< phase 3: the non-identity frame's VA
  UINT64              BlockPhysical;
  UINT64              HsavedRipExpected;

  //
  // Phase 4: the guest's paging view.  The VMCB save area is the state the
  // *hardware* uses; these are the values the guest sees, and the only source a
  // CR read is ever answered from.  The two differ wherever the intercept
  // sanitizes the live value (CR3 low bits, CR0 fixed bits) - never because the
  // VMM substituted its own state.
  //
  UINT64              GuestCr0View;   ///< CR0 as the guest wrote it (read shadow)
  UINT64              GuestCr3View;   ///< CR3 as the guest wrote it
  UINT64              GuestCr4View;   ///< CR4 as the guest wrote it
  UINT64              ShadowCr3;      ///< the guest's paging base while armed
  BOOLEAN             ShadowPaging;   ///< the CR0.PG illusion is armed
  BOOLEAN             CrInterceptsOn; ///< this VMCB carries the CR intercepts
  BOOLEAN             CrReadInterceptsOn;
  UINT32              Cr0Writes;      ///< intercept counters (evidence)
  UINT32              Cr3Writes;
  UINT32              Cr4Writes;
  UINT32              Cr0Reads;
  UINT32              Cr3Reads;
  UINT32              Cr4Reads;
  UINT32              CrGpInjected;   ///< architectural #GP(0) raised by policy
  UINT32              CrStops;        ///< transitions the policy refused
  UINT64              Cr0PgOffRip;    ///< where the illusion armed (the guest's mov cr0)
  UINT64              Cr0PgOnRip;     ///< where the illusion was left (same instruction class)
  BOOLEAN             Cr3WriteWhileArmed; ///< a CR3 write did NOT exit the illusion
  UINT64              LastCr0Write;   ///< the last value the guest asked for
  UINT64              LastCr3Write;
  UINT64              LastCr4Write;
  UINT64              LastCr0Read;    ///< the last value handed to the guest
  UINT64              LastCr3Read;

  //
  // Phase 5: the MSR intercept shadows and the counters the M3c evidence reads.
  // A shadow is the GUEST's architectural value; it is never the host's MSR
  // value, and the handler that answers a read is the only writer of the last
  // field it reports.  The VMCB save area is the hardware's copy of the same
  // state for the MSRs that have a VMCB field (EFER, PAT, SYSENTER_*,
  // STAR/LSTAR/CSTAR/FMASK) - both are updated together, and a mismatch is a
  // bug the KAT cannot see, so the collect step compares them.
  //
  UINT64              MsrEferView;
  UINT64              MsrPatView;
  UINT64              MsrStarView;
  UINT64              MsrLstarView;
  UINT64              MsrCstarView;
  UINT64              MsrFmaskView;
  UINT64              MsrSysenterCsView;
  UINT64              MsrSysenterEspView;
  UINT64              MsrSysenterEipView;
  UINT64              MsrApicBaseView;
  UINT64              MsrLastReadValue;
  UINT32              MsrLastRead;
  UINT32              MsrReads;        ///< MSR read intercepts taken
  UINT32              MsrWrites;       ///< MSR write intercepts taken
  UINT32              MsrRefusals;     ///< SVM-control MSRs refused (#GP(0))
  UINT32              MsrUnknown;      ///< accesses the policy cannot name
  UINT32              MsrLastRefused;
  BOOLEAN             MsrInterceptsOn; ///< this VMCB carries MSRPM intercepts
  UINT32              IoExits;         ///< I/O intercepts taken
  UINT32              IoWrites;
  UINT32              IoReads;
  UINT32              IoUnknown;       ///< ports the policy does not emulate
  UINT16              IoLastPort;
  UINT32              IoLastSize;
  UINT32              IoBytes;         ///< bytes the emulation moved
  BOOLEAN             IoInterceptsOn;

  //
  // Section 18: guest HLT is an idle, not a stop, for the OS-facing launch
  // guest.  Set by SvmLaunchGuestPrepare() (the launch VMCB builder); every
  // synthetic M1/M2/M3 test VMCB leaves it FALSE because there the HLT is the
  // test's completion signal and the run must end.  Read by SvmExitDispatch().
  // Both the writer and the reader run in the relocated copy, at launch time
  // and later, so this field is not part of SvmHostCheckCopySync()'s manifest
  // (which covers only values decided in the ORIGINAL image after the copy).
  //
  BOOLEAN             HltResumable;

  //
  // The OS-started AP (SvmAp.c).  ApGuestActive is set by the AP's own host
  // loop before it VMRUNs the OS's SIPI trampoline and read by the dispatcher,
  // which routes a later INIT to the re-park path instead of stopping the run.
  // ApReparkRequested is the dispatcher's answer to that INIT: the run ends and
  // the AP's host loop waits for the next vector.  Both are written and read in
  // the relocated copy by that CPU's own code; no other CPU touches them.
  //
  BOOLEAN             ApGuestActive;
  BOOLEAN             ApReparkRequested;
  UINT32              ApStarts;      ///< start VMRUNs this CPU entered
} SVM_VCPU;

//
// M2 evidence, one record per CPU that ran the guest.
//
typedef struct {
  BOOLEAN     Attempted;
  EFI_STATUS  Status;
  UINT32      CpuIndex;
  UINT64      VmcbPhysical;
  UINT64      HsavedPhysical;
  UINT32      Exits;             ///< VMRUN entries that produced a #VMEXIT
  UINT32      UdExits;           ///< EXITCODE 0x46 (#UD)
  UINT32      HltExits;          ///< EXITCODE 0x78 (HLT)
  UINT32      OtherExits;        ///< anything else (a failure to name)
  UINT32      Emulated;          ///< instructions EmulatorEmulateStream completed
  UINT64      FirstUdExitCode;
  UINT64      FirstUdRip;
  UINT64      SecondUdExitCode;
  UINT64      SecondUdRip;
  UINT64      OtherExitCode;
  UINT64      GuestPopcnt;       ///< as the guest read it, from its own memory
  UINT64      GuestCrc32;
  UINT64      GuestVerdict;      ///< 1 = the guest's own compare passed
  UINT64      HsavedRip;         ///< the page's RIP field (host, after VMRUN)
  UINT64      HsavedRsp;
  UINT64      HsavedRax;
  BOOLEAN     HsavedRipMatches;  ///< HsavedRip == the trampoline's return label
  BOOLEAN     HsavedRspMatches;  ///< HsavedRsp == the host RSP at VMRUN
  BOOLEAN     HsavedRaxMatches;  ///< HsavedRax == the VMCB physical address
} SVM_M2_RESULT;

//
// ---------------------------------------------------------------------------
// Phase 3: guest memory operands (M3a), EVENTINJ, and the length decoder.
// ---------------------------------------------------------------------------
//
// The M3a guest runs with 32-bit PAE paging on.  It reads its POPCNT and CRC32
// *sources* through a guest virtual address X that its own page tables map to a
// different guest physical frame Y (the non-identity mapping), while the native
// stores and the self-check use identity-mapped addresses.  X is chosen to be
// the physical address of a driver-owned decoy page, so a control run with the
// backend hook removed - where the emulator would translate X through the
// host's CR3 - reads a known different value instead of Y.
//
//   guest virtual X  = the physical address of the decoy page
//   guest physical Y = the data page (holds the real POPCNT/CRC32 sources)
//
// Both are below 4 GiB so the 32-bit guest can name them.
//
#define SVM_M3A_DATA_POPCNT_SRC   0   ///< 0x12345678, read through guest paging
#define SVM_M3A_DATA_CRC32_SRC    4   ///< 0x11223344, read through guest paging
#define SVM_M3A_DATA_POPCNT_RES   8   ///< native store of the emulated result
#define SVM_M3A_DATA_CRC32_RES    12
#define SVM_M3A_DATA_VERDICT      16  ///< 1 = both correct (guest's own compare)
#define SVM_M3A_DATA_DECODE_LEN   20  ///< decoder length at virtual X (from the driver)
#define SVM_M3A_DATA_DECODE_OK    24  ///< 1 = decoder returned success

//
// The decoy page's contents: values whose architectural answers differ from the
// real sources, so a host-CR3 translation is visible as a wrong value rather
// than as "probably wrong".
//
#define SVM_M3A_DECOY_POPCNT      0xFFFFFFFFu  ///< popcount 32, not 13
#define SVM_M3A_DECOY_CRC32       0x00000000u  ///< not 0x11223344

//
// Injection guest: the guest installs its own IDT (LIDT from guest memory),
// executes UD2, and the driver injects the #UD through VMCB.EVENTINJ.  The
// handler writes the marker below into the data page, advances the saved EIP
// past the two-byte UD2 and IRETs; the guest then writes the continue marker.
//
#define SVM_INJ_DATA_UD_MARK      0   ///< handler ran
#define SVM_INJ_DATA_CONTINUE     4   ///< guest resumed after IRET
#define SVM_INJ_DATA_IDTR         8   ///< 6-byte LIDT operand: limit, base
#define SVM_INJ_DATA_GDT          0x200 ///< 3 descriptors: null, code 0x08, data 0x10
#define SVM_INJ_UD_MARK_VALUE     0x5EED1234u
#define SVM_INJ_CONTINUE_VALUE    0xC0DE5678u
#define SVM_INJ_UD2_OFFSET        0x40  ///< code offset of the UD2 instruction
#define SVM_INJ_HANDLER_OFFSET    0x50  ///< code offset of the #UD handler
#define SVM_INJ_IDT_VECTOR        6

typedef struct {
  BOOLEAN     Attempted;
  EFI_STATUS  Status;
  UINT32      CpuIndex;
  UINT64      VmcbPhysical;
  UINT64      HsavedPhysical;
  UINT64      Cr3Guest;          ///< the PAE PDPT physical address in the VMCB
  UINT64      GuestVirtual;      ///< X: the non-identity guest virtual address
  UINT64      GuestPhysical;     ///< Y: the frame X must resolve to
  UINT64      DecoyPhysical;     ///< the frame X resolves to through host CR3
  UINT32      Exits;
  UINT32      UdExits;
  UINT32      HltExits;
  UINT32      OtherExits;
  UINT32      Emulated;
  UINT64      FirstUdRip;
  UINT64      SecondUdRip;
  UINT64      GuestPopcnt;       ///< as the guest read it back
  UINT64      GuestCrc32;
  UINT64      GuestVerdict;
  UINT8       DecodeLength;      ///< decoder result for virtual address X
  BOOLEAN     DecodeOk;
  //
  // The control run: same guest, same bytes, backend hook NOT registered.  A
  // wrong value or a fault here is what makes the hook load-bearing.
  //
  BOOLEAN     ControlRan;
  EFI_STATUS  ControlStatus;
  UINT32      ControlExits;
  UINT32      ControlUdExits;
  UINT32      ControlHltExits;
  UINT32      ControlOtherExits;
  UINT32      ControlEmulated;
  UINT64      ControlPopcnt;
  UINT64      ControlCrc32;
  UINT64      ControlVerdict;
  BOOLEAN     ControlFaulted;
  UINT64      ControlFaultVector;
  UINT64      ControlFaultCr2;
} SVM_M3A_RESULT;

typedef struct {
  BOOLEAN     Attempted;
  EFI_STATUS  Status;
  UINT32      CpuIndex;
  UINT64      VmcbPhysical;
  UINT64      HsavedPhysical;
  UINT32      Exits;
  UINT32      UdExits;
  UINT32      HltExits;
  UINT32      OtherExits;
  UINT32      Emulated;
  UINT32      Injected;          ///< events the dispatcher injected into the guest
  UINT64      FirstExitCode;
  UINT64      IdtBase;           ///< as the guest's LIDT left it in the VMCB
  UINT32      IdtLimit;
  UINT64      HandlerMarker;     ///< written by the guest's own #UD handler
  UINT64      ContinueMarker;    ///< written by the guest after IRET
  UINT64      UdRip;             ///< RIP of the intercepted UD2
} SVM_INJECT_RESULT;

typedef struct {
  UINT32      Cases;
  UINT32      Passed;
  UINT32      Failed;
  BOOLEAN     Ran;
  CHAR8       FirstFailure[32];
  UINT8       FirstFailureMode;
  UINT8       FirstFailureExpected;
  UINT8       FirstFailureActual;
  EFI_STATUS  FirstFailureStatus;
  BOOLEAN     BoundsCheckOk;    ///< a truncated fetch must fault, not decode
} SVM_DECODE_RESULT;

// ---------------------------------------------------------------------------
// Phase 4: CR intercepts, the CR0.PG illusion, and a guest that pages.
// ---------------------------------------------------------------------------
//
// WHY A TABLE AND NOT A PORT
// ==========================
// VT-x states its CR policy as a guest/host mask plus a read shadow, and its
// named decision (VmxThunkCr0Action) answers one question: "is this `mov cr0`
// the thunk's mode switch, the caller's paging commit, or a transition this
// model refuses?".  SVM has no thunk (a guest may run real mode and VM86
// natively), so that question does not exist - but the *paging* question does,
// and SVM answers it with no safety net: there is no CR0_FIXED0 to force PG=1,
// no VM-entry "invalid guest state" check, and the guest's CR3 is the real CR3
// while it runs.
//
// What SVM does have, and VT-x does not, is that the host's paging state is
// **not in the CRs at all while the guest runs**: VMRUN saved it into the HSAVE
// page and #VMEXIT reloads it from there, so no bit a guest can write reaches
// the host's translation.  That is why the SVM table has **no host-owned CR
// bits** (the twin of VT-x's PE|PG|CD|NW and VMXE rows) and why the CR0.PG
// illusion can be delivered *literally*: the guest really runs with PG=0 and
// linear == physical, which is exactly what VT-x's identity map fakes.
//
// The table therefore classifies, per CR, three things:
//   * a transition the VMM applies to the live VMCB state (the guest's own),
//   * a state that is architecturally legal but this walker cannot back
//     (32-bit non-PAE paging) - refused by name, fail-closed,
//   * a state the architecture itself rejects (#GP) - re-raised with RIP
//     unadvanced, because the intercept fired before the instruction retired.
//
typedef enum {
  SvmCr0NotPaging = 0,      ///< no PG change: an ordinary CR0 update
  SvmCr0EnterPaging,        ///< PG 0->1, PAE=1, CR3 usable: THE commit point
  SvmCr0EnterPagingNoPae,   ///< PG 0->1 with CR4.PAE=0: refused (no non-PAE walk)
  SvmCr0EnterPagingNoCr3,   ///< PG 0->1 with CR3 naming no table: refused
  SvmCr0LeavePaging,        ///< PG 1->0, LMA=0: the illusion arms, CR3 remembered
  SvmCr0LeavePagingLong,    ///< PG 1->0 while LMA=1: native #GP; the illusion catches it
  SvmCr0ClearPe,            ///< PE 1->0: real mode, native on SVM (no VM86 thunk)
  SvmCr0SetPe,              ///< PE 0->1: protected mode
  SvmCr0PagedRealMode,      ///< PG=1 with PE=0: architecturally #GP(0)
  SvmCr0RejectReserved,     ///< reserved/illegal bit combination: #GP(0)
  SvmCr0RejectLongModePe,   ///< PE=0 while LMA=1: #GP; not modelled
  SvmCr0ActionCount
} SVM_CR0_ACTION;

typedef enum {
  SvmCr3Install = 0,        ///< paged: becomes the live CR3, TLB flushed on entry
  SvmCr3Remember,           ///< armed: recorded; the PG=1 write is the commit
  SvmCr3LowBitsMasked,      ///< aligned value differs from what the guest wrote
  SvmCr3RejectAddress,      ///< bits above MAXPHYADDR: #GP(0), RIP unadvanced
  SvmCr3ActionCount
} SVM_CR3_ACTION;

typedef enum {
  SvmCr4Accept = 0,         ///< every bit is inside the part's supported set
  SvmCr4RejectReserved,     ///< a bit this part does not implement: #GP(0)
  SvmCr4RejectClearPae,     ///< clearing PAE while PG=1: #GP(0) (SDM Vol. 3A)
  SvmCr4ActionCount
} SVM_CR4_ACTION;

//
// A CR read is answered from exactly one place.  It is an enum rather than a
// comment so the KAT can pin it: answering from the VMCB field would be correct
// only while the view and the field agree, and the whole point of the illusion
// is that they are allowed not to.
//
typedef enum {
  SvmCrReadSoftwareView = 0 ///< the vCPU's GuestCr{0,3,4}View
} SVM_CR_READ_SOURCE;

//
// Bits this part owns in the guest's CR0/CR4 - i.e. the VT-x guest/host mask.
// Zero on SVM, and the KAT pins it: if a future change decides the VMM must own
// a CR0 bit (as VT-x owns CD|NW so its identity map keeps caching on), that
// decision has to appear here, in the log, and in the design doc.
//
#define SVM_CR0_HOST_OWNED_MASK   0ULL
#define SVM_CR4_HOST_OWNED_MASK   0ULL

//
// CR0 bits the part forces on / refuses to accept, applied to the LIVE value
// only (the view keeps what the guest wrote).  ET (bit 4) reads 1 on every part
// with an FPU; CR0.NW+CD and NW without CD are #GP (the classifier rejects them
// before this is reached).
//
#define SVM_CR0_FIXED0_MASK       BIT4
#define SVM_CR0_SUPPORTED_MASK    (BIT31 | BIT30 | BIT29 | BIT18 | BIT16 | BIT5 | \
                                   BIT4 | BIT3 | BIT2 | BIT1 | BIT0)

//
// CR4 bits a K8/K10 implements (VME..OSXMMEXCPT).  Everything above is
// reserved on these parts: VMXE (bit 13) is Intel's, and a guest that sets it
// must see the same #GP the silicon would raise.
//
#define SVM_CR4_SUPPORTED_MASK    (BIT10 | BIT9 | BIT8 | BIT7 | BIT6 | BIT5 | \
                                   BIT4 | BIT3 | BIT2 | BIT1 | BIT0)

//
// CR4 bits the guest may set that the part cannot load into the live register
// and that therefore live in GuestCr4View only: OSXSAVE (bit 18).  The shared
// CPUID overlay advertises XSAVE/OSXSAVE (the driver emulates XSAVE), so the
// guest's `mov cr4, OSXSAVE` must be accepted and read back: the live CR4
// cannot hold it on a K8/K10 (no XSAVE, so loading it would #GP), exactly the
// split the VT-x back-end makes with the VMCS CR4 read shadow.
//
#define SVM_CR4_VIEW_ONLY_MASK    BIT18

//
// The guest's physical-address width.  K8/K10 are 36-bit parts, so a CR3 with a
// bit above 35 set is a #GP(0) (SDM: reserved bits in CR3).
//
#define SVM_GUEST_PHY_ADDR_BITS   36

//
// M3b: the guest that pages.  Data-page layout (dwords; the guest is 32-bit).
//
// The records start at 0x100 on purpose: V maps to the *start* of the data page
// (Y+0), which holds the POPCNT source the emulator must read through the
// guest's tables.  A record at Y+0 would overwrite that source before the
// operand is fetched - the first version of this test did exactly that.
//
//   +0x100 CR0 as read at entry (unpaged, the guest's launch view)
//   +0x104 CR3 as read at entry
//   +0x108 CR0 read back after the guest enabled paging
//   +0x10C CR3 read back after the guest loaded its own tables
//   +0x110 CR4 read back
//   +0x114 the POPCNT result, read through the guest's own tables
//   +0x118 the guest's branch-free verdict
//   +0x11C the CR3 value the guest wrote (for the driver's own comparison)
//
#define SVM_M3B_DATA_CR0_ENTRY    0x100
#define SVM_M3B_DATA_CR3_ENTRY    0x104
#define SVM_M3B_DATA_CR0_BACK     0x108
#define SVM_M3B_DATA_CR3_BACK     0x10C
#define SVM_M3B_DATA_CR4_BACK     0x110
#define SVM_M3B_DATA_POPCNT_RES   0x114
#define SVM_M3B_DATA_VERDICT      0x118
#define SVM_M3B_DATA_CR3_WRITTEN  0x11C

#define SVM_M3B_CR4_PAE           0x00000020u
#define SVM_M3B_CR0_PAGED         0x80000011u   ///< PG|PE|ET: what the guest asks for
#define SVM_M3B_CR0_UNPAGED       0x00000011u   ///< PE|ET: the launch value

//
// One M3b run record.  The test runs the same guest three times on the same
// CPU: the production policy, then two controls that each remove one half of
// the mechanism and must converge on a *different* observable answer.
//
typedef struct {
  BOOLEAN     Attempted;
  EFI_STATUS  Status;
  UINT32      CpuIndex;
  UINT64      VmcbPhysical;
  UINT64      HsavedPhysical;
  //
  // The production run.
  //
  UINT64      HostCr3;           ///< the host's live CR3 at launch (never the guest's)
  UINT64      LaunchCr3;         ///< what the VMCB named at launch (the guest's view)
  UINT64      GuestT2;           ///< the page tables the guest loads itself
  UINT64      GuestVirtual;      ///< V: the virtual address the guest reads through
  UINT64      GuestPhysical;     ///< Y: where the guest's own tables send V
  UINT64      Cr0Entry;
  UINT64      Cr3Entry;
  UINT64      Cr0Back;
  UINT64      Cr3Back;
  UINT64      Cr4Back;
  UINT64      GuestPopcnt;
  UINT64      GuestVerdict;
  UINT32      Exits;
  UINT32      UdExits;
  UINT32      HltExits;
  UINT32      OtherExits;
  UINT32      Emulated;
  UINT32      CrReadExits;       ///< CR0/CR3/CR4 read intercepts taken
  UINT32      CrWriteExits;      ///< CR0/CR3/CR4 write intercepts taken
  UINT32      Cr4WriteExits;
  UINT32      Cr0WriteExits;
  UINT32      Cr3WriteExits;
  UINT32      CrGpInjected;
  UINT64      Cr0PgOffRip;       ///< the guest's `mov cr0` that armed the illusion
  UINT64      Cr0PgOnRip;        ///< the guest's `mov cr0` that left it
  BOOLEAN     Cr3SwitchObserved; ///< the CR3 write preceded the PG=1 write
  BOOLEAN     IllusionVerified;  ///< read-backs equal what the guest wrote
  BOOLEAN     MemoryResolved;    ///< the POPCNT operand came from Y, not the decoy
  BOOLEAN     HostPagingInvisible; ///< no guest-visible CR3 ever equalled HostCr3
  //
  // Control A: write intercepts cleared.  The guest's writes execute natively;
  // the read shadow is never updated, so the guest reads back the launch values.
  //
  BOOLEAN     ControlARan;
  UINT32      ControlACrWriteExits;
  UINT64      ControlACr0Back;
  UINT64      ControlACr3Back;
  UINT64      ControlAVerdict;
  //
  // Control B: read intercepts cleared, with the VMCB deliberately seeded with
  // the host's live CR3.  The guest then reads the host's page-table base -
  // the exact leak the read intercept exists to prevent.
  //
  BOOLEAN     ControlBRan;
  UINT64      ControlBCr3Entry;
  BOOLEAN     ControlBLeakedHostCr3;
  UINT64      ControlBCr0Back;
  UINT64      ControlBVerdict;
} SVM_M3B_RESULT;

//
// The CR policy KAT: pure functions, no VMRUN, no SVM instruction.
//
typedef struct {
  UINT32      Cases;
  UINT32      Passed;
  UINT32      Failed;
  BOOLEAN     Ran;
  CHAR8       FirstFailure[40];
} SVM_CR_POLICY_RESULT;

//
// M3c: the MSR/I-O guest.  Data-page layout (dwords; the guest is 32-bit and
// unpaged, so a data-page offset plus the page's physical address is a complete
// address for it).  The IDT lives at 0x800 (256 gates, 2 KiB) and the LIDT
// operand at 0x120, deliberately clear of the records.
//
#define SVM_M3C_DATA_EFER_ENTRY   0x100  ///< RDMSR EFER before anything else
#define SVM_M3C_DATA_EFER_BACK    0x104  ///< RDMSR EFER after the WRMSR
#define SVM_M3C_DATA_PAT_BACK     0x108  ///< RDMSR PAT after the WRMSR
#define SVM_M3C_DATA_GP_COUNT     0x10C  ///< the guest's own #GP handler count
#define SVM_M3C_DATA_CONTINUE     0x110  ///< written after the second refusal
#define SVM_M3C_DATA_LSR          0x114  ///< the IN from the UART's LSR
#define SVM_M3C_DATA_IO_SENT      0x118  ///< bytes the guest OUTed
#define SVM_M3C_DATA_IDTR         0x120  ///< 6-byte LIDT operand (limit, base)
#define SVM_M3C_DATA_GDT          0x400  ///< 3 descriptors: null, code 0x08, data 0x10
#define SVM_M3C_DATA_IDT          0x800  ///< 256 interrupt gates

#define SVM_M3C_CODE_ENTRY        0x00
#define SVM_M3C_CODE_HANDLER      0x400  ///< the #GP(0) handler (well clear of the main code)

//
// The I/O half of M3c runs the marker at CPL 3, and that is not a stylistic
// choice.  This harness consults the IOPM only from its legacy `allow_io()`
// permission path, which the I/O instructions reach when
// `CR0.PE && (VM86 || CPL > IOPL)` (cpu/io.cc).  A CPL-0 guest with IOPL=0
// therefore never reaches the map and its I/O executes natively - measured:
// zero I/O exits, marker on COM1, `HVM_IO` counter 0.  Silicon consults the
// IOPM for every I/O instruction in a guest regardless of CPL/IOPL, so the
// production run must drive the ring-3 path to exercise the intercept on both.
// The CPL-0 variant is kept as the control (no map, no exits, bytes still
// reach the UART).
//
#define SVM_M3C_RING3_CODE        0x200  ///< the ring-3 marker code
#define SVM_M3C_GDT_LIMIT         0x0027 ///< 5 descriptors
#define SVM_M3C_SEL_CODE0         0x0008
#define SVM_M3C_SEL_DATA0         0x0010
#define SVM_M3C_SEL_CODE3         0x001B
#define SVM_M3C_SEL_DATA3         0x0023

#define SVM_M3C_EFER_WRITTEN      0x00000801u  ///< SCE|NXE - writable on a K8
#define SVM_M3C_PAT_WRITTEN       0x00070406u  ///< PA0=6 (UC-), PA4=7 (WB), ...
#define SVM_M3C_HSAVE_BOGUS       0x12345000u  ///< a page a guest would love to own
#define SVM_M3C_CONTINUE_VALUE    0xC0DE5678u
#define SVM_M3C_IO_MARKER         "M3C-IO-OK\n"
#define SVM_M3C_IO_MARKER_LEN     10
#define SVM_M3C_GP_VECTOR         13
#define SVM_M3C_IDT_LIMIT         0x07FFu

typedef struct {
  BOOLEAN     Attempted;
  EFI_STATUS  Status;
  UINT32      CpuIndex;
  UINT64      VmcbPhysical;
  UINT64      HsavedPhysical;
  //
  // The production run.
  //
  UINT64      HostEferAtEntry;   ///< what the HOST's EFER was (never the guest's view)
  UINT64      HostPatAtEntry;
  UINT64      HostPatAfter;      ///< must be unchanged: the handler never wrote it
  UINT64      EferEntry;         ///< the guest's first RDMSR EFER
  UINT64      EferBack;          ///< after its WRMSR EFER
  UINT64      PatBack;
  UINT64      GpCount;           ///< the guest's own #GP handler ran twice
  UINT64      ContinueMarker;
  UINT64      Lsr;               ///< the value the IN returned
  UINT64      IoSent;
  UINT32      Exits;
  UINT32      HltExits;
  UINT32      OtherExits;
  UINT32      MsrExits;
  UINT32      MsrReadExits;      ///< counted by the vCPU (reads)
  UINT32      MsrWriteExits;
  UINT32      MsrRefusals;
  UINT32      MsrUnknown;
  UINT32      IoExits;
  UINT32      IoReadExits;
  UINT32      IoWriteExits;
  UINT32      IoBytes;
  UINT32      IoExitCode;        ///< the exit code the handler decoded (must be 0x7B)
  UINT32      IoRunExits;        ///< every exit the I/O run took
  UINT32      IoRunHlt;          ///< of which HLT
  UINT32      IoRunOther;        ///< of which anything else (a stop)
  UINT32      IoRunOtherCode;    ///< the first other EXITCODE, when there was one
  UINT64      IoFirstRip;        ///< the first I/O exit's guest RIP
  UINT64      IoLastRip;         ///< the last I/O exit's guest RIP
  BOOLEAN     EferShadowed;      ///< the guest read back what it wrote, not the host's
  BOOLEAN     MsrRefused;        ///< both SVM-control accesses became #GP(0)
  BOOLEAN     IoEmulated;        ///< every marker byte went through the handler
  //
  // Control A: the MSRPM is all zero.  The guest's MSR accesses execute natively,
  // so it reads the HOST's EFER (SVME set) and VM_CR does not fault.
  //
  BOOLEAN     ControlARan;
  UINT64      ControlAEferEntry;
  UINT64      ControlAGpCount;
  UINT32      ControlAMsrExits;
  //
  // Control B: the IOPM's serial bits are clear.  The bytes still reach the
  // UART natively, but no I/O exit is taken.
  //
  BOOLEAN     ControlBRan;
  UINT32      ControlBIoExits;
  UINT64      ControlBIoSent;
  UINT64      ControlBLsr;       ///< its own native IN of the LSR
} SVM_M3C_RESULT;

extern SVM_VCPU  gSvmVcpu[SVM_MAX_VCPU];

// ---------------------------------------------------------------------------
// Phase 5: the MSRPM and IOPM policies, and the deferred launch.
// ---------------------------------------------------------------------------
//
// WHY A POLICY FUNCTION AND NOT A TABLE OF BYTES
// ==============================================
// The VT-x backend states its MSR policy twice: as `mWolfdalePassthroughMsrs[]`
// (bits cleared -> the access executes natively) and as `mInterceptMsrs[]`
// (bits set -> the access becomes a VM exit and `HandleMsrRead`/`HandleMsrWrite`
// answer it from a per-CPU shadow).  The bitmap bytes in between are an
// *encoding* detail of VMX: 4 KiB, one bit per MSR, four quadrants.
//
// The SVM MSRPM is a different encoding of the same decisions - 8 KiB, two bits
// per MSR (read/write), four 2 KiB blocks - and the IOPM is a third (12 KiB, one
// bit per port).  Porting bytes would port the encoding, so this backend states
// the same policy as a table of *rows* (MSR -> intercept read? intercept write?
// what does the handler do?) and derives both bitmaps from it.  The RX/refusal
// classes are the VMX handler's classes, named for what they do:
//
//   PassThrough   the VT-x bitmap leaves the bits CLEAR: the MSR exists on the
//                 target and the guest's access must reach the real hardware
//                 (MTRRs: there is no EPT on a K8, so the guest's memory types
//                 ARE the machine's).
//   Shadow        the VT-x bitmap sets the bits and HandleMsrRead/Write answer
//                 from VMX_CPU_CONTEXT.  Here the shadow lives in SVM_VCPU and,
//                 for the MSRs the VMCB can carry, in the VMCB save area too.
//   RefuseSvm    no VT-x twin: an AMD machine-control MSR (VM_CR, SMM_CTL,
//                 VM_HSAVE_PA).  The access is intercepted on both directions
//                 and answered with #GP(0), RIP unadvanced - the architectural
//                 "this register is not yours", which is also what the part
//                 would do if the guest were running natively and the BIOS had
//                 locked it.
//
// A read-only MSR is a Shadow row with the write bit set and FaultOnWrite, the
// same distinction `INTERCEPT_MSR.ReadOnly/FaultOnWrite` carries on the VT-x
// side (MCG_CAP).
//
typedef enum {
  SvmMsrPassThrough = 0,   ///< no intercept: the guest's access is the hardware's
  SvmMsrShadow,            ///< intercept both directions, answer from the shadow
  SvmMsrRefuseSvm,         ///< intercept both directions, answer #GP(0)
  //
  // Outside the MSRPM's four blocks there are no permission bits at all.  With
  // MSR_PROT active the processor intercepts such an access unconditionally
  // (APM 15.11), so it is neither shadowable nor passable: the only answer is
  // the hardware's own #GP(0) for an MSR this part does not implement.  Named
  // rather than folded into PassThrough so the KAT can pin the difference
  // between "in range, bit clear" and "not encodable at all".
  //
  SvmMsrRefuseUnmapped,    ///< outside the MSRPM: always intercepted, answer #GP(0)
  SvmMsrActionCount
} SVM_MSR_ACTION;

typedef struct {
  UINT32        Msr;
  CONST CHAR8   *Name;
  UINT8         Bits;       ///< SVM_MSRPM_READ | SVM_MSRPM_WRITE
  SVM_MSR_ACTION Action;
} SVM_MSR_POLICY_ROW;

typedef struct {
  UINT32      Msr;
  UINTN       Offset;       ///< byte offset in the 8 KiB map (APM block)
  UINTN       HarnessOffset;///< the same bit under the harness's linear layout
  UINT8       Bits;
  BOOLEAN     InTable;
  BOOLEAN     InMsrpm;      ///< inside one of the APM's four 2 KiB blocks
  SVM_MSR_ACTION Action;
  CONST CHAR8 *Name;
} SVM_MSR_POLICY_LOOKUP;

//
// The KAT: both encoders plus every row of both policies, pinned.
//
typedef struct {
  UINT32      Cases;
  UINT32      Passed;
  UINT32      Failed;
  BOOLEAN     Ran;
  CHAR8       FirstFailure[48];
  UINT32      MsrRows;
  UINT32      MsrIntercepted;
  UINT32      MsrPassThrough;
  UINT32      IoInterceptedPorts;
} SVM_MSR_IO_POLICY_RESULT;

#if SSE42HV_SVM_LAUNCH
/**
  Classify one MSR the way the VT-x bitmap does, and say where its two bits go
  in the SVM map.  Pure: no VMCB, no MSR access, no allocation - which is what
  lets the boot KAT pin every row without a VMRUN.
**/
VOID
SvmMsrPolicyLookup (
  IN  UINT32                  Msr,
  OUT SVM_MSR_POLICY_LOOKUP   *Lookup
  );

/**
  Write one MSR's permission bits into an 8 KiB MSRPM (APM block AND the
  harness's block, when they differ - see SVM_MSRPM_BOCHS_SHIFT).
**/
VOID
SvmMsrpmWrite (
  IN OUT UINT8   *Msrpm,
  IN     UINT32   Msr,
  IN     UINT8    Bits
  );

/**
  Program the whole MSR map from the policy table.  Everything not in the table
  is zero: the access executes natively.
**/
VOID
SvmMsrpmEncode (
  OUT UINT8    *Msrpm,
  IN  UINTN     Size
  );

/**
  Is this port intercepted?  The UART blocks are, everything else is not; see
  the policy table for why (it is a decision, not an accident).
**/
BOOLEAN
SvmIoPolicyIntercepts (
  IN UINT16  Port
  );

/**
  Program the 12 KiB I/O permissions map.  Bit set = intercept.
**/
VOID
SvmIopmEncode (
  OUT UINT8   *Iopm,
  IN  UINTN    Size
  );

/**
  Name for a policy row's action, for the log and the KAT.
**/
CONST CHAR8 *
SvmMsrActionName (
  IN SVM_MSR_ACTION  Action
  );

/**
  Pin the MSR and I/O policies and both encoders.  Pure; runs in the launch
  build with the other self-tests so a policy change has to be a deliberate
  change here too.
**/
VOID
SvmRunMsrIoPolicySelfTest (
  OUT SVM_MSR_IO_POLICY_RESULT  *Result
  );

/**
  M3c: a guest that reads and writes intercepted MSRs and intercepted I/O
  ports.  It proves four things at once, each with a control:

    1. RDMSR EFER/WRDSR EFER are intercepts and the guest reads back exactly
       what it wrote (the shadow), never the host's EFER.
    2. RDMSR VM_CR and WRMSR VM_HSAVE_PA are intercepted and REFUSED with
       #GP(0); the guest's own #GP handler runs and the guest continues.
    3. OUT to the intercepted serial port reaches the real UART through the
       VMM's emulation (the bytes appear on COM1, from the guest, with the
       exit count to prove they went through the handler), and IN from the
       same block is answered by the handler.
    4. Control A: with the MSRPM programmed as all-pass-through the guest reads
       the HOST's EFER (SVME set, LME whatever the firmware had) and the VM_CR
       read does not fault - the map, not the handler, is load-bearing.
       Control B: with the IOPM serial bit cleared the guest's bytes still reach
       the UART but no I/O exit is taken.

  The run happens from the DXE image (before ExitBootServices), like every
  test before it; the deferred launch is what changes that (SvmRunDeferredLaunch).
**/
EFI_STATUS
SvmRunMsrIoGuestTest (
  OUT SVM_M3C_RESULT  *Result
  );

EFI_STATUS
SvmRunMsrIoGuestTestAllCpus (
  OUT SVM_M3C_RESULT  *Results,
  OUT UINTN           *CpuCount
  );

//
// The host identity map under a guest that owns its paging (phase 5).  This is
// the piece VT-x does not have: the host CR3 is whatever the driver installed,
// so the exit path has to stay mapped after the guest replaces CR3 with its own
// tables.  The evidence is the run itself - the exit path handled a CPUID exit
// (whose handler decoded the instruction through the GUEST's tables) and a HLT
// exit while CR3 was the identity PML4, the guest wrote its marker after it had
// paging on, and HSAVE reloaded the PML4 on every exit.
//
typedef struct {
  BOOLEAN     Attempted;
  EFI_STATUS  Status;
  UINT32      CpuIndex;
  UINT64      HostCr3Before;     ///< the firmware's CR3, restored afterwards
  UINT64      HostCr3During;     ///< the identity PML4 the host ran on
  UINT64      HostCr3After;      ///< HSAVE's reload, after both exits
  UINT64      GuestCr3;          ///< the guest's own tables (VMCB.Save.Cr3)
  UINT64      GuestMarker;       ///< written by the guest after paging came on
  UINT32      Exits;
  UINT32      CpuidExits;        ///< EXITCODE 0x72
  UINT32      HltExits;          ///< EXITCODE 0x78
  UINT32      OtherExits;        ///< anything else: a fault the test must not hide
  UINT64      ExitPathRip;       ///< the exit path's own RIP (the dispatcher's)
  UINT32      ExitPathInCopy;    ///< 1 = the exit path ran from the relocated copy
} SVM_IDMAP_RESULT;

/**
  Prove the host identity map under a guest that changes CR3.

  The guest starts unpaged, loads its own page tables, sets CR4.PAE and CR0.PG
  (so from then on its own translation is live), executes CPUID - an intercept
  whose handler has to fetch the instruction through the guest's tables and then
  write the VMCB and read its own state, i.e. through the HOST's map - writes a
  marker, and halts.  The driver installs the identity PML4 as CR3 for the run
  and checks that it is still the live CR3 inside the exit path (HSAVE reload)
  and after it.

  With no identity map the first instruction fetch after #VMEXIT would fault:
  the relocated copy's linear addresses are not in the firmware's tables.

  @param[out] Result  The evidence record.
  @retval EFI_SUCCESS        Every check passed.
  @retval EFI_NOT_READY      The relocated copy or the PML4 does not exist.
  @retval other              The guest did not complete its own sequence.
**/
EFI_STATUS
SvmRunIdentityMapTest (
  OUT SVM_IDMAP_RESULT  *Result
  );
#endif // SSE42HV_SVM_LAUNCH

//
// The deferred launch (phase 5, task 2).  All of it is bring-up code: a shipped
// image has no relocation, no identity map and no SVM instruction.
//
#if SSE42HV_SVM_LAUNCH
/**
  Build this backend's identity page tables (0..4 GiB, 2 MiB pages, the top
  512 MiB of that as UC) from EfiReservedMemoryType and publish the PML4
  physical address.  The runtime-surviving copy of the image was already made at
  the very start of the driver entry by the vendor-neutral
  VmxHostRelocateSelfEarly(), which also called SvmHostAdoptImageCopy(); the
  driver runs from that copy and there is no second copy here.  Called at
  driver entry, before any guest can run.

  The differences from the VT-x twin, both load-bearing:
    * this backend builds and installs its own identity map (the SVM host CR3 is
      whatever the driver installs; VMX's is a VMCS host field), and the copy is
      FORCED below 4 GiB so one map covers both the exit path and every
      guest-physical access it makes;
    * nothing here touches a VMX MSR or the VMX arena: on a K8 those are #GP.

  @param[in] ImageHandle  The driver's own image handle (unused; kept so the
                          signature matches the VT-x prepare hook).

  @retval EFI_SUCCESS  The identity map is built and its physical address is
                       published.
  @retval other        Nothing was published; the deferred launch must refuse.
**/
EFI_STATUS
SvmHostPrepare (
  IN EFI_HANDLE  ImageHandle
  );

/**
  Adopt the vendor-neutral image copy made at the very start of the driver
  entry (VmxHostRelocateSelfEarly): records the original/copy bases and sizes
  in the ORIGINAL image before the byte copy, so the copy inherits them and
  SvmHostRelocated() is correct from its first instruction.  SvmHostPrepare()
  then only builds the identity page tables.

  @param[in] OriginalBase  Base of the firmware-loaded DXE image.
  @param[in] OriginalSize  Size of the DXE image.
  @param[in] CopyBase      Base of the relocated copy below 4 GiB.
  @param[in] CopySize      Size of the relocated copy.
**/
VOID
SvmHostAdoptImageCopy (
  IN EFI_PHYSICAL_ADDRESS  OriginalBase,
  IN UINTN                 OriginalSize,
  IN EFI_PHYSICAL_ADDRESS  CopyBase,
  IN UINTN                 CopySize
  );

/**
  TRUE when SvmHostPrepare succeeded: a relocated copy exists, so the exit path
  can outlive ExitBootServices.
**/
BOOLEAN
SvmHostReady (
  VOID
);

/**
  Physical address of this backend's identity PML4, or 0 when it was not built.
  This is the value the backend loads into CR3 before the first post-EBS VMRUN.
**/
UINT64
SvmHostPml4Physical (
  VOID
  );

/**
  Physical base of the relocated copy, or 0.
**/
UINT64
SvmHostImagePhysical (
  VOID
  );

/**
  Translate an address in the ORIGINAL image into the relocated copy (which is
  what the exit path runs from).  Returns the original address unchanged when no
  copy exists or the address is outside the image.
**/
UINTN
SvmHostRelocated (
  IN UINTN  Address
  );

/**
  Call SvmHostCopyProbe() through the relocated address and report where the
  code actually ran.  The probe returns its own RIP, so a call that landed in
  the copy answers with an address inside [copy, copy + size); the original
  would answer with one inside the DXE image.  This is the proof that the
  ExitBootServices wrapper's SvmHostRelocated (SvmDeferredLaunch) call is the
  same mechanism, exercised while a failure can still be reported.
**/
EFI_STATUS
SvmHostCheckRelocatedCall (
  OUT UINT64  *RanAt,
  OUT UINT64  *Expected,
  OUT UINT64  *Original
  );

/**
  The RIP of the most recent exit-path entry (the C dispatcher, as it runs from
  the relocated copy after a launch) and whether it was inside the copy.
**/
VOID
SvmHostExitPathEvidence (
  OUT UINT64  *Rip,
  OUT UINT32  *InCopy
  );

/**
  Publish one scalar into the relocated copy.  A no-op when no copy exists.
**/
VOID
SvmHostSyncScalar (
  IN VOID   *Variable,
  IN UINTN  Size
  );

/**
  Number of copy-sync fields that differ between the original image and the
  copy.  Zero is the only acceptable answer before a launch: a drifted field is
  a forgotten publish, and the exit path would read a stale value.
**/
UINTN
SvmHostCheckCopySync (
  VOID
  );

/**
  Number of CPUs the guest is told it has, or 0 before the launch pin ran.
  The deferred launch virtualizes CPU0 only, so SvmPinGuestCpuSet() (SvmHost.c)
  clears the Enabled flag of every other MADT processor entry and this returns
  1; Svm.c's CPUID handler then reports the same count in the topology leaves.
  Every earlier SVM test guest runs with 0 and sees the hardware values.
**/
UINT32
SvmHostGuestCpuCount (
  VOID
  );

/**
  Arm the deferred launch: prepare the BSP's VMCB/HSAVE/bitmaps and remember
  that ExitBootServices must launch.  Allocation happens HERE (at driver entry),
  never at ExitBootServices.
**/
EFI_STATUS
SvmArmDeferredLaunch (
  IN EFI_HANDLE  ImageHandle
  );

/**
  TRUE when SvmArmDeferredLaunch succeeded.
**/
BOOLEAN
SvmDeferredLaunchArmed (
  VOID
  );

/**
  Disarm a previously armed deferred launch.  The CPU gate's AMD branch arms at
  driver entry (SvmArmDeferredLaunch), then runs its own gates - the host
  identity-map self-test among them - which can still REFUSE the install.  A
  refusal that leaves the launch armed is a fail-closed violation: SvmDeferredLaunch
  and Sse42HvDeferredLaunch both check SvmDeferredLaunchArmed() and would fire the
  launch at ExitBootServices even though the driver refused the machine.  Call
  this from every refusal path that runs after the arming, so the armed flag and
  the refusal decision can never disagree.  The launch itself is allocation-free
  and refuses with EFI_NOT_READY when unarmed; disarming only flips the flag the
  launch already checks.
**/
VOID
SvmDisarmDeferredLaunch (
  VOID
  );

/**
  Publish the AMD-V guest-paging provider (the VMCB's CR0/CR3/CR4/EFER) to the
  instruction emulator for an OS-facing VMRUN, and withdraw it afterwards.

  The pre-EBS self-tests do this for their own runs; the deferred launch
  (SvmHost.c) and the S3 wake entry (SvmS3.c) must do it too, or an emulated
  instruction fetched at a guest virtual address is read as if it were
  physical.
**/
VOID
SvmPagingStateProviderOn (
  IN SVM_VCPU  *Vcpu
  );

VOID
SvmPagingStateProviderOff (
  VOID
  );

/**
  Stop the firmware's periodic timer and drain its pending notifications before
  the capture launch.  The launch runs inside the ExitBootServices wrapper with
  the TPL raised, so the guest's first instruction is the caller's
  `gBS->RestoreTPL`: without this the terminal driver's 20 ms TimerEvent is
  dispatched as the guest, and an I/O intercept path slower than 20 ms makes
  CoreRestoreTpl()'s pending-event loop unbounded.  Root-mode drain only; a
  no-op when the fallback path runs after boot services may be gone.
**/
VOID
SvmLaunchQuiesceTimer (
  IN BOOLEAN  BootServicesIntact
  );

/**
  Reset the per-CPU exit counters immediately before VMRUN so the launch's
  evidence (and the M3 summary) describes the launch alone, not the M2/M3c
  tests that ran before it.
**/
VOID
SvmLaunchResetCounters (
  IN UINTN  CpuIndex
  );

/**
  The launch itself, from the gBS->ExitBootServices wrapper: allocation-free,
  boot services untouched, TPL raised by the caller.  Captures the calling
  context as the guest (the firmware and the payload that called
  ExitBootServices become the guest), installs this backend's identity map as
  the host CR3, enables SVM, and VMRUNs.  It returns only when the guest stops
  (HLT or an exit the dispatcher cannot handle) or when the launch failed, so a
  successful launch turns the caller into a guest and the EBS wrapper below it
  keeps running in non-root.

  @param[in] BootServicesIntact  TRUE from the EBS wrapper (boot services are
                                 still usable by the caller), FALSE from the
                                 notification fallback.
**/
EFI_STATUS
SvmDeferredLaunch (
  IN BOOLEAN  BootServicesIntact
  );

/**
  TRUE once SvmDeferredLaunch has entered the guest.  The exit dispatcher uses
  it to keep the OS-facing launch's HLT an idle even if the per-VCPU BOOLEAN is
  not visible from the image the dispatcher runs from.  This is the same
  cross-image rule the EFER read follows: the answer must not depend on which
  copy of a software flag is live.
**/
BOOLEAN
SvmHostLaunchGuestActive (
  VOID
  );

/**
  The launch stop refusal, called by AsmSvmLaunchGuest's unwind with RSP on the
  VMM-owned host stack AFTER the guest has run.  It never returns: it names the
  stop, restores EFER from the VMM-owned saved value, and halts.  Returning to
  the caller's frame is impossible by construction - that frame is guest stack
  once the first #VMEXIT has happened.
**/
VOID
EFIAPI
SvmHostStopRefuse (
  IN UINTN  Status
  );

/**
  The signature the ExitBootServices wrapper calls through a relocated address.
**/
typedef
EFI_STATUS
(*SVM_DEFERRED_LAUNCH_FN) (
  IN BOOLEAN  BootServicesIntact
  );

/**
  Fill the BSP guest VMCB from the LIVE firmware state.  Called by the launch
  trampoline with the caller's RIP/RSP/RFLAGS, so the guest's first instruction
  is the instruction after the `call` - the VT-x capture-and-launch design,
  expressed as a VMCB instead of a VMCS.
**/
EFI_STATUS
SvmLaunchGuestPrepare (
  IN UINT64  VmcbPhysical,
  IN UINT64  VmcbVirtual,
  IN VOID    *GuestState,
  IN UINTN   CpuIndex,
  IN UINT64  GuestRip,
  IN UINT64  GuestRsp,
  IN UINT64  GuestRflags
  );

/**
  The deferred launch's trampoline: capture the caller's context, ask
  SvmLaunchGuestPrepare() to build the VMCB, then VMRUN.  Returns only on
  failure or when the guest stops; the return value is the dispatcher's
  decision (0 = the guest halted cleanly).

  @param[in] VmcbPhysical  Physical address of the prepared VMCB.
  @param[in] VmcbVirtual   Host VA of the same page (identity mapped).
  @param[in] GuestState    This CPU's GUEST_CPU_STATE slot.
  @param[in] CpuIndex      Logical CPU index.
  @param[in] HostStackTop  This CPU's launch host stack top (16-byte aligned,
                           identity mapped).  VMRUN runs with RSP here; the
                           resume frame lives on that stack, never on the
                           caller's, so the guest cannot overwrite it.
**/
UINTN
AsmSvmLaunchGuest (
  IN UINT64  VmcbPhysical,
  IN UINT64  VmcbVirtual,
  IN VOID    *GuestState,
  IN UINTN   CpuIndex,
  IN UINTN   HostStackTop
  );

/**
  The instruction after the launch trampoline's `vmrun`: VM_HSAVE_PA.RIP at the
  first #VMEXIT of a deferred launch, and the twin of AsmSvmVmrunReturnPc.
**/
extern UINT8  AsmSvmLaunchReturnPc[];

/**
  Give this CPU its per-CPU block (VMCB, HSAVE, IOPM, MSRPM, guest pages) and
  publish the six physical addresses.  Public wrapper over the static
  SvmVcpuPrepare() so the deferred-launch arming path in SvmHost.c can call it.
**/
EFI_STATUS
SvmVcpuPrepareForLaunch (
  IN UINTN  CpuIndex
  );

/**
  Direct COM2 evidence from the AP path and from the exit path after
  ExitBootServices.  Not DEBUG: the serial library's readiness poll is an I/O
  exit per poll inside the launch guest (docs/SVM_AP_PHASE_A.md section 2), so
  the park, the re-park and the AP start write the UART themselves.
**/
VOID
SvmApSerial (
  IN CONST CHAR8  *Text
  );

VOID
SvmApSerialHex (
  IN CONST CHAR8  *Label,
  IN UINT32        Value
  );

/**
  The same two writers for HOST mode (the AP path and the exit handlers), where
  a transmitter-ready poll is a direct port read rather than an I/O #VMEXIT.
  They wait, so a shared UART does not truncate the line.
**/
VOID
SvmApSerialHost (
  IN CONST CHAR8  *Text
  );

VOID
SvmApSerialHexHost (
  IN CONST CHAR8  *Label,
  IN UINT32        Value
  );

/**
  The CPU's current TPR (CR8).  The VMCB's IntCtl.V_TPR is seeded from it at
  every guest entry that cares, exactly as the BSP launch does.
**/
UINT8
SvmReadTpr (
  VOID
  );

/**
  The OS-started AP's 64-bit host loop (SvmAp.c).  Called by the low-memory
  stub's long-mode block with the physical address of one SVM_AP_PARK_ENTRY; it
  never returns.  Its address is published into the parameter table through
  SvmHostRelocated(), so an AP's exits are dispatched by the relocated copy -
  the same code the BSP's exits run from.
**/
VOID
EFIAPI
SvmApGuestEntry (
  IN UINT32  EntryPa
  );

/**
  Phase A AP path (SvmAp.c): pre-stage every AP into SVM at driver init, then
  park them from an ExitBootServices notification.  SvmApPrepareLaunch()
  refuses (and the launch is therefore not armed) when an AP cannot be staged
  or the stub cannot be installed; SvmApVerifyLaunchInvariant() refuses the
  launch unless every CPU the guest will see is one this backend runs under
  SVM.  SvmApAllParked() is evidence only - the enforcement is the guest halt
  in the notification if a park fails.
**/
EFI_STATUS
SvmApPrepareLaunch (
  VOID
  );

/**
  Park every pre-staged AP.  Called by the gBS->ExitBootServices wrapper after
  the original ExitBootServices has returned, so the firmware's own EBS AP
  handshake has already run.  Runs as the launch guest; never returns to boot
  services and never executes STGI.
**/
VOID
SvmApParkAfterEbs (
  VOID
  );

/**
  Record one exit of an OS-started AP in that AP's status page.  Called from
  SvmExitDispatch(); the sender's exit path prints the record
  (SvmApIcrReportStart), because the AP and the BSP share one UART.
**/
VOID
SvmApTraceExit (
  IN UINTN   CpuIndex,
  IN UINT32  ExitCode,
  IN UINT64  GuestRip,
  IN UINT64  GuestCr0,
  IN UINT64  GuestCsBase
  );

//
// The APIC-ID -> logical-CPU-index table (Vmx.c, also declared in Internal.h).
// The emulator's per-CPU state resolution uses it, so the SVM backend must
// publish it into the relocated copy - the copy is made before the table is
// filled, and an AP whose id is missing is sent to the out-of-range sentinel
// slot (its CPUID/MSR answers never reach its own registers).
//
extern UINT8  mApicIdToCpuIndex[256];

EFI_STATUS
SvmApVerifyLaunchInvariant (
  IN UINT32  GuestVisibleCpus
  );

/**
  The APIC IDs the guest may be told about: the BSP plus every AP that is
  pre-staged into SVM with the park/start stub installed.  Returns 0 when the AP
  machinery is not armed, which makes the caller fall back to the one-CPU pin.
**/
UINTN
SvmApGuestCpuSet (
  OUT UINT32  *ApicIds,
  IN  UINTN    MaxIds
  );

BOOLEAN
SvmApAllParked (
  VOID
  );

/**
  The ICR capture's state machine, entered from the launch guest's #VMEXIT
  dispatcher (Svm.c) for every exit of the virtualized BSP.

  SvmApIcrMaybeArm() is the "arm between the AP's intercepted INIT and the
  first sample" half: it is called on every exit of the sender CPU; the first
  one observed after a parked AP reports `InitSeen` arms PAUSE (bit 23) and
  RDTSC (bit 14) in this CPU's VMCB.  VMRUN reloads the intercept vector, so
  the very next VMRUN runs with both clock instructions intercepted.  It is a
  no-op before the EBS park and after the capture is decided.

  SvmApIcrHandleIntercept() owns a PAUSE/RDTSC exit while the capture is armed:
  it reads the sender's ICR at 0xFEE00300, classifies a STARTUP (delivery mode
  110b) whose physical destination is one of the parked APs, takes Vector[7:0]
  as VV, masked to bits 19:0 and 31:24 (Bochs stores reserved bits where
  silicon reads zero), publishes VV to that AP and disarms both bits.  A sample
  that is not a STARTUP is counted, and the first one narrows the arming to
  PAUSE only: the pre-SIPI Windows stall is an RDTSC loop, and leaving RDTSC
  armed there would turn one 10 ms KeStallExecutionProcessor into a storm of
  exits (measured: a Bochs #VMEXIT is ~200 us of host time).  The bound is a
  maximum number of polled exits and a TSC window; on either the capture is
  refused by name, both bits are disarmed, VV is never published and the API
  stays parked - the guest keeps the one-CPU pin.

  The intercepted instruction still executes architecturally: PAUSE is a no-op,
  RDTSC returns the TSC in EDX:EAX.  Both advance RIP by the decoded length and
  the dispatcher resumes the guest.

  @param[in,out] Vmcb      This CPU's launch VMCB (control area is written).
  @param[in]     CpuIndex  This CPU's index.

  @retval TRUE   The capture is armed and this VMCB now intercepts PAUSE|RDTSC.
**/
BOOLEAN
SvmApIcrMaybeArm (
  IN OUT SVM_VMCB  *Vmcb,
  IN     UINTN      CpuIndex
  );

/**
  Handle one PAUSE/RDTSC exit while the capture is armed.

  @param[in,out] Vmcb      This CPU's launch VMCB.
  @param[in,out] Guest     The spilled guest state.
  @param[in]     ExitCode  SVM_EXIT_PAUSE or SVM_EXIT_RDTSC.
  @param[in]     CpuIndex  This CPU's index.

  @retval TRUE   The exit was consumed (the instruction was emulated and RIP
                 advanced); the dispatcher must resume the guest.
  @retval FALSE  The capture is not armed; the caller must not swallow the
                 exit (this cannot happen while the bits are armed).
**/
BOOLEAN
SvmApIcrHandleIntercept (
  IN OUT SVM_VMCB  *Vmcb,
  IN     UINT64     ExitCode,
  IN     UINT64     GuestRip,
  IN     UINTN      CpuIndex
  );

/**
  TRUE once the capture has published VV to a parked AP (evidence only).
**/
BOOLEAN
SvmApIcrCaptured (
  VOID
  );

/**
  The VV resolution cascade: scan -> cache -> capture -> pin.

  At the first exit of the sender CPU after a parked AP reports `InitSeen` -
  i.e. at the point where that AP's stub is waiting for a VV - the resolver
  answers in this order:

    1. SCAN (preferred, gated): read low physical memory below the VGA/ROM hole
       and identify the OS's real-mode trampoline by structural identity.  The
       scan runs at most once per boot.  It is gated on a positively identified
       OS: Windows 10/11 x64 desktop build 19041..26100, identified through the
       guest's own KUSER_SHARED_DATA page (build/product/architecture/system
       root), or Linux x86-64, identified by the page's self-referential
       prologue.  It must return EXACTLY ONE candidate; zero or two-or-more is
       a refusal.  A hit is published to the parked AP and cached.
    2. CACHE: an earlier scan or ICR capture in this boot already produced VV.
       Reusing it does not read the ICR and does not scan again.
    3. CAPTURE: arm PAUSE+RDTSC and sample the sender's ICR (the pre-existing
       mechanism), bounded exactly as before.  A captured VV joins the cache.
    4. PIN: nothing resolved.  The AP stays parked and the one-CPU pin stands,
       unchanged and fail-closed.

  `SvmApVvInvalidate()` clears both the cache and the "scan already ran" flag at
  a boot/resume boundary, so a new OS trampoline is never served from an old
  answer.  Every resolution writes one `[AP-VV] source=Scan|Cache` line (the
  capture keeps its `[AP-ICR-CAPTURE] source=Icr` line), so a log names the
  tier that answered.
**/
VOID
SvmApVvInvalidate (
  IN CONST CHAR8  *Why
  );

/**
  Read guest linear memory through the guest's page tables (the scan's OS
  identification probe).  See Svm.c: a fault is refused, never guessed.
**/
EFI_STATUS
SvmReadGuestLinearForAp (
  IN  SVM_VMCB  *Vmcb,
  IN  UINT64     LinearAddress,
  OUT VOID      *Buffer,
  IN  UINTN      Length
  );

/**
  The NMI doorbell (Phase B follow-up).

  The window proves the VMRUN control-area latch: a write to the sender's VMCB
  from another CPU is inert until the sender's next VMRUN, so the sender has to
  be given an exit at the moment the AP's INIT lands.  The AP's INIT handler
  cannot arm the sender, but it can ring it: an NMI sent through its own xAPIC
  (delivery mode 100b) is not gated by RFLAGS.IF and is rare enough to leave
  the NMI intercept (vector 3 bit 1, #VMEXIT 0x61) armed from launch until the
  ICR is captured or the bounded window closes.

  `SvmApDoorbellArmAtLaunch()` is the launch-time half: it answers TRUE only
  when an AP was pre-staged, the below-1-MiB stub is installed and the host NMI
  gate can be installed (the driver's 4 KiB IDT table).  The caller then sets
  SVM_INTERCEPT_NMI in the launch VMCB.

  `SvmApHandleNmi()` is the #VMEXIT(0x61) half.  The AP sets its status page's
  DoorbellSeq before ringing; the sender's host takes the latched NMI(s) in the
  host (STGI -> host IDT vector 2, CLGI), consumes exactly one when the AP's
  sequence is outstanding, arms PAUSE+RDTSC, and forwards one remaining real
  NMI to the guest through EVENTINJ type 2 (one event per VMRUN).  A 0x61 with
  no outstanding doorbell is a real NMI: it is taken in the host and forwarded,
  never swallowed and never delivered twice (the host-take consumes the
  physical NMI that the intercept left pending; EVENTINJ delivers the guest
  copy).

  @param[in,out] Vmcb      This CPU's launch VMCB (control area is written).
  @param[in]     CpuIndex  This CPU's index.
  @param[out]    Forward   TRUE when the caller must set EVENTINJ type NMI.

  @retval TRUE   This dispatcher owns 0x61 on this CPU.
**/
BOOLEAN
SvmApDoorbellArmAtLaunch (
  VOID
  );

/**
  Mirror the pre-staging decision into the relocated copy (status-page physical
  addresses, machine CPU count and the doorbell enable).  Called from
  SvmArmDeferredLaunch after SvmApPrepareLaunch.
**/
VOID
SvmApSyncDoorbellState (
  VOID
  );

BOOLEAN
SvmApHandleNmi (
  IN OUT SVM_VMCB  *Vmcb,
  IN     UINTN      CpuIndex,
  OUT    BOOLEAN    *Forward
  );

/**
  Close an armed capture window from a non-clock exit (the sender halted).  The
  AP stays parked, VV is never published, and the one-CPU pin stands.
**/
VOID
SvmApIcrSenderHalted (
  IN OUT SVM_VMCB  *Vmcb
  );

/**
  Take every pending NMI in the host: STGI releases the NMI that the NMI
  intercept left latched (APM Vol. 2 Table 15-13/15-21.9), the host IDT vector
  2 gate consumes it, CLGI re-masks.  Returns the number of host NMI handler
  entries (0 when the gate is not installed).  Reuses the existing STGI/CLGI
  wrappers so the launch profile still contains exactly the same SVM
  instructions.
**/
UINT32
SvmHostTakePendingNmi (
  VOID
  );

/**
  The physical address of the backend's identity PML4 (0..4 GiB, 2 MiB pages).
  The AP start path needs it to construct the AP's 64-bit host context after
  #VMEXIT(INIT): SVM has no HOST_CR3 field, so the host trampoline installs
  this map itself before it can call the driver's own code.
**/
UINT64
SvmHostIdentityPml4Physical (
  VOID
  );

BOOLEAN
SvmHostNmiGateReady (
  VOID
  );

VOID
SvmHostInstallNmiGate (
  VOID
  );

VOID
SvmHostRestoreNmiGate (
  VOID
  );

//
// Written by the assembly NMI gate in SvmExitAsm.S; read by
// SvmHostTakePendingNmi().  The gate is installed in the relocated copy, so
// this variable is that copy's.
//
extern volatile UINT64  mSvmHostNmiTakes;

/**
  Re-seed the guest-visible CR and MSR views from the VMCB.  Called after a VMCB
  is filled from live state, so every value the exit path answers a read from
  starts as the guest's launch state.
**/
VOID
SvmVcpuViewsFromVmcb (
  IN OUT SVM_VCPU  *Vcpu
  );

/**
  Fill one flat segment record (selector, attributes, 4 GiB limit, base 0).
  Shared by every VMCB builder in this backend and by the launch path.
**/
VOID
SvmFillFlatSegment (
  IN OUT SVM_SEGMENT  *Segment,
  IN     UINT16        Selector,
  IN     UINT16        Attrib
  );

/**
  Note one #VMEXIT of a DEFERRED-LAUNCH guest (CPU0).  A no-op for every
  pre-EBS test run and for an OS-started AP: the counters below describe the
  BSP's launch, and an AP's exits are its own evidence (SvmAp.c's [AP-START] /
  [AP-STOP] lines).
**/
VOID
SvmLaunchNoteExit (
  IN UINT32  ExitCode,
  IN UINTN   CpuIndex
  );

/**
  The deferred launch's record, for the log line the launch prints before it
  hands over: the guest's entry RIP and CR3, the host CR3 installed for the exit
  path, and the exits observed so far.
**/
VOID
SvmLaunchEvidence (
  OUT UINT64  *GuestRip,
  OUT UINT64  *GuestCr3,
  OUT UINT64  *HostIdentityCr3,
  OUT UINT64  *Exits
  );
#endif // SSE42HV_SVM_LAUNCH


#if SSE42HV_SVM_LAUNCH
/**
  Classify a guest `mov cr0` for the SVM backend.  Pure: no memory access, no
  VMCB, no side effects, so the boot KAT can pin every row without a launch.

  @param[in] RequestedCr0  What the guest asked for.
  @param[in] ViewCr0       The guest's current CR0 view.
  @param[in] ViewCr4       The guest's current CR4 view (PAE).
  @param[in] ViewCr3       The guest's current CR3 view (the paging base).
  @param[in] ViewEfer      The guest's current EFER view (LME).

  @return the transition class; see SVM_CR0_ACTION for what each means.
**/
SVM_CR0_ACTION
SvmCr0Action (
  IN UINT64  RequestedCr0,
  IN UINT64  ViewCr0,
  IN UINT64  ViewCr4,
  IN UINT64  ViewCr3,
  IN UINT64  ViewEfer
  );

/**
  Classify a guest `mov cr3`.  Paged: install; armed: remember; a value with
  reserved bits: #GP(0).
**/
SVM_CR3_ACTION
SvmCr3Action (
  IN UINT64   RequestedCr3,
  IN BOOLEAN  ShadowArmed,
  IN BOOLEAN  LongMode
  );

/**
  Classify a guest `mov cr4`: supported bits, reserved bits, and the one
  architectural #GP (clearing PAE while paging).
**/
SVM_CR4_ACTION
SvmCr4Action (
  IN UINT64   RequestedCr4,
  IN BOOLEAN  PagingEnabled
  );

/**
  The value the hardware will use for a CR3 the guest wrote.  PAE paging uses
  bits 31:5 as the PDPT base, IA-32e uses 63:12; both ignore the low bits the
  guest may have set, and the *view* deliberately keeps them.
**/
UINT64
SvmCr3ForLive (
  IN UINT64   RequestedCr3,
  IN BOOLEAN  LongMode
  );

/**
  Constant name for a CR0 action ("EnterPaging", ...), for the log and the KAT.
**/
CONST CHAR8 *
SvmCr0ActionName (
  IN SVM_CR0_ACTION  Action
  );

/**
  Pin the CR policy table.  Runs without SVM support; called from DxeMain with
  the other launch-build self-tests, so a change to a classification row has to
  be a deliberate change here too.
**/
VOID
SvmRunCrPolicySelfTest (
  OUT SVM_CR_POLICY_RESULT  *Result
  );

/**
  M3b: the guest that pages.  The guest starts unpaged, writes CR4.PAE, loads
  its own CR3 and enables CR0.PG (three write intercepts), executes a POPCNT
  with a memory operand that only resolves through its own tables, and reads
  CR0/CR3/CR4 back to compare with what it wrote.  Then two controls.
**/
EFI_STATUS
SvmRunPagingGuestTest (
  OUT SVM_M3B_RESULT  *Result
  );

EFI_STATUS
SvmRunPagingGuestTestAllCpus (
  OUT SVM_M3B_RESULT  *Results,
  OUT UINTN           *CpuCount
  );
#endif // SSE42HV_SVM_LAUNCH

/**
  Publish this CPU's absolute physical addresses into the relocated image copy.
  A no-op before VmxHostPrepare has built the copy (which is the normal case for
  the bring-up test at driver entry); phase 3's ExitBootServices launch path
  must call this again after VmxHostPrepare.
**/
VOID
SvmPublishVcpu (
  IN UINTN  CpuIndex
  );

#if SSE42HV_SVM_LAUNCH
/**
  M2: run the POPCNT/CRC32 guest on this CPU, take its #UD exits, hand the
  instruction bytes to the existing EmulatorEmulateStream(), write the result
  back into the guest's saved state and VMRUN again.  Leaving SVM re-arms GIF
  (SvmDisable) for whichever context runs next.

  @param[out] Result          Filled on return (Attempted is set even on failure).
**/
EFI_STATUS
SvmRunEmulationTest (
  OUT SVM_M2_RESULT  *Result
  );

/**
  The two-CPU proof: run M2 on this CPU, then (when EFI_MP_SERVICES is
  available) on every AP, each with its own VMCB and HSAVE page, and report
  the per-CPU records.

  @param[out] Results   Array of SVM_MAX_VCPU records, filled per CPU.
  @param[out] CpuCount  Number of CPUs that produced a record.
**/
EFI_STATUS
SvmRunEmulationTestAllCpus (
  OUT SVM_M2_RESULT  *Results,
  OUT UINTN          *CpuCount
  );

/**
  M3a: run the POPCNT/CRC32 memory-operand guest (32-bit PAE paging on, the
  sources behind a non-identity mapping) with the SVM paging-state provider
  registered, then run the same guest again with the provider cleared as a
  control.  The first run must produce the architectural values; the control
  must produce a different value or a fault - otherwise the hook is not what
  makes the translation correct.

  @param[out] Result  Filled on return (Attempted is set even on failure).
**/
EFI_STATUS
SvmRunMemoryOperandTest (
  OUT SVM_M3A_RESULT  *Result
  );

/**
  The M3a two-CPU proof: this CPU first, then every AP when EFI_MP_SERVICES is
  available.  Each CPU has its own VMCB, page tables and decoy page.
**/
EFI_STATUS
SvmRunMemoryOperandTestAllCpus (
  OUT SVM_M3A_RESULT  *Results,
  OUT UINTN           *CpuCount
  );

/**
  EVENTINJ: run the injection guest.  The guest installs its own IDT, executes
  UD2; the dispatcher finds no emulation for it, sets VMCB.EVENTINJ and resumes.
  The guest's #UD handler must run, record a marker, skip the UD2 and IRET, and
  the guest must record the continue marker before HLT.
**/
EFI_STATUS
SvmRunInjectionTest (
  OUT SVM_INJECT_RESULT  *Result
  );

EFI_STATUS
SvmRunInjectionTestAllCpus (
  OUT SVM_INJECT_RESULT  *Results,
  OUT UINTN              *CpuCount
  );

/**
  Decoder self-test: decode the NASM-assembled encodings in SvmDecodeTests.h
  through a flat fetch callback, then decode one encoding through the M3a
  guest's own page tables.  Pure software; no VMRUN.
**/
VOID
SvmRunDecoderSelfTest (
  OUT SVM_DECODE_RESULT  *Result
  );

/**
  The trampoline.  Spills the guest GPR/XMM file, calls SvmExitDispatch(), and
  VMRUNs again until the dispatcher says stop.  Returns the dispatcher's last
  value (0 = the guest halted cleanly, non-zero = stop/failure).

  @param[in] VmcbPhysical  The value VMRUN takes in RAX.
  @param[in] VmcbVirtual   Host VA of the same page (1:1 mapped).
  @param[in] GuestState    This CPU's GUEST_CPU_STATE slot (&gGuest[CpuIndex]).
  @param[in] CpuIndex      Logical CPU index (also selects gSvmVmrunRsp[]).
**/
UINTN
AsmSvmRunLoop (
  IN UINT64  VmcbPhysical,
  IN VOID    *VmcbVirtual,
  IN VOID    *GuestState,
  IN UINTN    CpuIndex
  );

/**
  The C half of the exit path: one call per #VMEXIT with the guest's spilled
  state already in GuestState.  EFIAPI: the trampoline hardcodes the Microsoft
  x64 convention, like VmxExitAsm.S.

  @retval 0  resume the guest (state written back into the VMCB)
  @retval 1  stop: the guest halted, or the exit could not be handled
**/
UINTN
EFIAPI
SvmExitDispatch (
  IN UINT64  VmcbVirtual,
  IN VOID    *GuestState,
  IN UINTN   CpuIndex
  );

/**
  The host RSP at the VMRUN instruction, per CPU, recorded by the trampoline.
  It is one of the three fields the M2 evidence compares against the HSAVE
  page the CPU wrote.
**/
extern UINT64  gSvmVmrunRsp[SVM_MAX_VCPU];

/**
  The instruction after the trampoline's `vmrun`.  VM_HSAVE_PA.RIP must equal
  it: that is the CPU-vs-driver proof that the host save page is the one the
  CPU actually used.
**/
extern UINT8  AsmSvmVmrunReturnPc[];

//
// The host NMI gate installed for the NMI doorbell (SvmExitAsm.S).  The vector
// 2 gate counts host entries and IRETs; every other vector halts the host
// (fail closed: the gate window is only open for the NMI handoff).
//
extern UINT8  AsmSvmHostNmiGate[];
extern UINT8  AsmSvmHostUnexpectedGate[];
#endif // SSE42HV_SVM_LAUNCH

/**
  Probe the host CPU for AMD-V.  Never writes architectural state and never
  dereferences a physical address: CPUID and two RDMSRs only.  Safe to call
  before any allocation and before the CPU gate has accepted anything.

  @param[out] Info  Filled on return; zeroed first.

  @retval EFI_SUCCESS        The probe completed (the verdict is in the Info).
  @retval EFI_INVALID_PARAMETER  Info is NULL.
**/
EFI_STATUS
SvmProbeHost (
  OUT SVM_HOST_INFO  *Info
  );

/**
  Classify a completed probe.  This is the only place the policy lives, so a
  unit test can exercise the same decode the runtime gate uses.
**/
SVM_SUPPORT_VERDICT
SvmClassifyHost (
  IN CONST SVM_HOST_INFO  *Info
  );

/**
  Constant ASCII name for a verdict, for the serial log and the refusal record.
**/
CONST CHAR8 *
SvmVerdictName (
  IN SVM_SUPPORT_VERDICT  Verdict
  );

/**
  What the driver did about VM_CR.SVMDIS.  "Firmware disabled it" and
  "firmware *locked* it" are different machines: the first can be undone in
  software (and must be, so a usable K8 does not need a BIOS change), the
  second cannot and is the only state the boot menu may offer to fix in NVRAM.
**/
typedef enum {
  SvmSelfEnableNotApplicable = 0, ///< not AMD, or no SVM CPUID bit
  SvmSelfEnableAlreadyOn,         ///< SVMDIS=0: usable with no write
  SvmSelfEnableUnlockable,        ///< SVMDIS=1, LOCK=0: software may clear it
  SvmSelfEnableEnabled,           ///< SVMDIS cleared and EFER.SVME set, verified
  SvmSelfEnableLocked,            ///< SVMDIS=1, LOCK=1: firmware must change it
  SvmSelfEnableFailed             ///< a write did not stick (refuse, do not guess)
} SVM_SELF_ENABLE;

/**
  Clear VM_CR.SVMDIS when the firmware left it writable, then set EFER.SVME.

  The APM makes VM_CR.SVMDIS the firmware's veto.  When LOCK is clear that
  veto is writable by software, and a hypervisor that needs SVM should lift
  it itself rather than send the user to the BIOS: this is the AMD half of
  the "enable it if the firmware did not lock it" rule.

  The write is verified by re-reading VM_CR, then EFER is written and
  re-read.  A failed read-back is reported as SvmSelfEnableFailed; the caller
  must refuse, not retry.

  @param[in,out] Info        A completed SvmProbeHost() result; the VM_CR and
                             EFER fields are refreshed after a write.
  @param[in]     AllowWrite  FALSE runs the decision without touching an MSR
                             (the shipped build has no backend to use SVM, so
                             it reports SvmSelfEnableUnlockable instead of
                             changing a machine it will refuse anyway).

  @return the outcome; see SVM_SELF_ENABLE.
**/
SVM_SELF_ENABLE
SvmSelfEnableVmcr (
  IN OUT SVM_HOST_INFO  *Info,
  IN     BOOLEAN         AllowWrite
  );

/**
  Short human-readable description of the CPU class ("K8 rev F", "K10", ...)
  for the boot log.  Never returns NULL.
**/
CONST CHAR8 *
SvmCpuClassName (
  IN CONST SVM_HOST_INFO  *Info
  );

/**
  Turn SVM on for the current CPU: set EFER.SVME and program VM_HSAVE_PA.

  The caller owns the 4 KiB HSAVE page and its physical address.  On return
  the CPU is in SVM host mode: VMRUN/VMLOAD/VMSAVE/VMMCALL/STGI/CLGI are now
  legal, and the next #VMEXIT would load host state from the HSAVE page (so
  nothing may run between this call and a launch that violates that state).

  @param[in]  HsavedPa  Physical address of the 4 KiB-aligned HSAVE page.
  @param[out] SavedEfer EFER as read before the write (for SvmDisable).

  @retval EFI_SUCCESS            EFER.SVME is set and reads back set.
  @retval EFI_UNSUPPORTED        VM_CR.SVMDIS is set: firmware disabled SVM.
  @retval EFI_DEVICE_ERROR       SVME did not stick (locked or unsupported).
  @retval EFI_INVALID_PARAMETER  HsavedPa is not 4 KiB aligned.
**/
EFI_STATUS
SvmEnable (
  IN  UINT64  HsavedPa,
  OUT UINT64  *SavedEfer
  );

/**
  Turn SVM off again, restore the EFER the caller saved and re-arm event
  delivery (STGI) before EFER.SVME is cleared.  Must run on the same CPU as
  SvmEnable and only while not in a guest.

  #VMEXIT clears GIF (APM Vol. 2 section 15.6) and every event - INIT, NMI, SMI
  and maskable interrupts - stays pending while it is clear (section 15.17).
  The AP needs this before it returns to the firmware's wake path (otherwise the
  EBS INIT stays latched and the 2-CPU handshake deadlocks in WaitApWakeup);
  the BSP needs it for exactly the same reason between its own SVM tests and
  the deferred launch, where the firmware's timer/NMI/SMI delivery must keep
  running.  STGI is #UD with SVME=0, hence the order.
**/
EFI_STATUS
SvmDisable (
  IN UINT64  SavedEfer
  );

#if SSE42HV_SVM_GIF_SELFTEST && SSE42HV_SVM_LAUNCH
/**
  Diagnostic-only (SSE42HV_SVM_GIF_SELFTEST): prove event delivery after the
  last SVM test by timing an EFI timer event with GIF set, with GIF deliberately
  cleared (CLGI) and after the next STGI.  See Svm.c for the three probes.
**/
VOID
SvmGifSelfTest (
  IN CONST CHAR8  *Where
  );

/**
  Diagnostic-only: the same three-case probe from ReadyToBoot, where the timer
  arch protocol is installed and every SVM test has already run.
**/
VOID
SvmGifEbsProbe (
  VOID
  );
#endif

#if SSE42HV_SVM_LAUNCH
/**
  Minimal bring-up test: build a VMCB whose guest is a flat 32-bit protected
  mode context that executes `mov eax, imm32; cpuid; hlt`, intercept CPUID and
  HLT, take both #VMEXITs, and report the EXITCODE and RIP of each.

  It is the SVM equivalent of the VT-x path's first VMLAUNCH: proof that the
  instruction executes, the VMCB is accepted, and EXITCODE is written where
  this driver reads it.  It is NOT the backend: no shadow paging, no GPR swap,
  no dispatch table, no per-CPU state.

  On return every resource is freed and EFER.SVME is restored.

  @param[out] Result  Filled on return (Attempted set even on failure).
**/
EFI_STATUS
SvmRunMinimalLaunchTest (
  OUT SVM_LAUNCH_RESULT  *Result
  );
#endif

//
// Assembly wrappers (hw/svm/SvmAsm_sysv.S and SvmAsm_ms.S, exactly one emits
// symbols per build; see VmxAsmAbi.h for the ABI selection).
//
#if SSE42HV_SVM_LAUNCH
VOID
AsmSvmVmrun (
  IN UINT64  VmcbPhys
  );

VOID
AsmSvmVmmcall (
  VOID
  );

VOID
AsmSvmVmload (
  IN UINT64  VmcbPhys
  );

VOID
AsmSvmVmsave (
  IN UINT64  VmcbPhys
  );

VOID
AsmSvmStgi (
  VOID
  );

VOID
AsmSvmClgi (
  VOID
  );
#endif

#endif // __SSE42HV_SVM_H__
