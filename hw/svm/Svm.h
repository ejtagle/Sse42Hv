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
    * The release profiles compile all of this out: SSE42HV_SVM_LAUNCH is 0 by
      default and the assembly bodies are #if'd on it, so the Wolfdale image
      contains no SVM instruction.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef __SSE42HV_SVM_H__
#define __SSE42HV_SVM_H__

#include <Uefi.h>
#include <Library/BaseLib.h>

//
// Build policy (SSE42HV_SVM_LAUNCH / SSE42HV_SVM_BACKEND) lives in one small
// header so the bring-up scripts can rewrite the staged copy instead of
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

#define SVM_EFER_SVME                BIT12
#define SVM_EFER_LME                 BIT8    ///< long mode enable (guest-writable)
#define SVM_EFER_LMA                 BIT10   ///< long mode active (read-only, = LME & CR0.PG)

#define SVM_VM_CR_LOCK               BIT3
#define SVM_VM_CR_SVMDIS             BIT4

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
  UINT64  Intercept;                ///< 0x00C instruction intercepts (bits 0-63)
  UINT8   Reserved1[0x28];          ///< 0x014-0x03B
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
// Intercept bits.  The 64-bit Intercept field is two 32-bit vectors: bits
// 0-31 = intercept vector 1 (same numbering as APM Table B-4), bits 32-63 =
// vector 2.  Arithmetic intercept bits are named SVM_INTERCEPT_* directly.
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
#define SVM_VCPU_BLOCK_PAGES     16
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

extern SVM_VCPU  gSvmVcpu[SVM_MAX_VCPU];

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
  back into the guest's saved state and VMRUN again.

  @param[out] Result  Filled on return (Attempted is set even on failure).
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
  Turn SVM off again and restore the EFER the caller saved.  Must run on the
  same CPU as SvmEnable and only while not in a guest.
**/
EFI_STATUS
SvmDisable (
  IN UINT64  SavedEfer
  );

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
