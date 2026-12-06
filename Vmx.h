/** @file
  VMX constants, VMCS field IDs, and exit-reason definitions.

  These values come straight from Intel SDM Vol. 3C, appendix H
  (VMCS field encodings) and Vol. 3C -28 (VM-exit reasons).  The numeric
  field IDs encode width (1<<13 | 2<<13 ...), access type (0=full, 1=high),
  index, and type.  We keep them as raw UINT32 so we don't depend on a
  UefiCpuPkg internal header layout that has shifted historically.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef __VMX_H__
#define __VMX_H__

#include <Uefi.h>
#include <Library/BaseLib.h>

//
// VMCS field encoding helpers (SDM Vol. 3C, App. H).
//   bit 13..14 = width:  0=16, 1=64, 2=32, 3=natural
//   bit 0      = access: 0=full, 1=high (64-bit only, for the high half)
//   bits 10..11= index
//   bits 1..9  = type
//
//
// VMCS field encoding helper (Intel SDM Vol. 3D, App. H).
//
//   bits 13:14 = width:  0=16, 1=64, 2=32, 3=natural
//   bits 10:11 = type:   0=control, 1=read-only, 2=guest, 3=host
//   bits  1:9  = index (the field's index within its width/type class,
//                        per the SDM table; NOT the segment selector)
//   bit  0     = access: 0=full, 1=high (high 32 bits of a 64-bit field)
//
// The two middle bit-fields were swapped in an earlier revision of this
// file, which silently produced wrong VMCS field IDs and caused every
// VMWRITE to fail with VM_INSTRUCTION_ERROR.  A separate validator
// (scripts/validate_vmcs_fields.py) cross-checks every constant below
// against the canonical SDM / Linux-vmx.h values.
//
#define VMCS_FIELD(Type, Index, Access, Width) \
  (((Width) << 13) | ((Type) << 10) | ((Index) << 1) | (Access))

//
// Widths
//
#define VMX_WIDTH_16       0
#define VMX_WIDTH_64       1
#define VMX_WIDTH_32       2
#define VMX_WIDTH_NATURAL  3

//
// Access
//
#define VMX_ACCESS_FULL   0
#define VMX_ACCESS_HIGH   1

//
// Field types
//
#define VMX_TYPE_CONTROL              0
#define VMX_TYPE_READ_ONLY            1
#define VMX_TYPE_GUEST                2
#define VMX_TYPE_HOST                 3

// ---------------------------------------------------------------------------
// 16-bit control fields  (SDM H.1)
// ---------------------------------------------------------------------------
#define VMCS_VPID                           VMCS_FIELD(VMX_TYPE_CONTROL, 0, VMX_ACCESS_FULL, VMX_WIDTH_16)
#define VMCS_POSTED_INTR_NV                 VMCS_FIELD(VMX_TYPE_CONTROL, 1, VMX_ACCESS_FULL, VMX_WIDTH_16)
#define VMCS_EPTP_INDEX                     VMCS_FIELD(VMX_TYPE_CONTROL, 2, VMX_ACCESS_FULL, VMX_WIDTH_16)

//
// 16-bit guest-state  (SDM H.4.1)
//
#define VMCS_GUEST_ES_SELECTOR              VMCS_FIELD(VMX_TYPE_GUEST, 0, VMX_ACCESS_FULL, VMX_WIDTH_16)
#define VMCS_GUEST_CS_SELECTOR              VMCS_FIELD(VMX_TYPE_GUEST, 1, VMX_ACCESS_FULL, VMX_WIDTH_16)
#define VMCS_GUEST_SS_SELECTOR              VMCS_FIELD(VMX_TYPE_GUEST, 2, VMX_ACCESS_FULL, VMX_WIDTH_16)
#define VMCS_GUEST_DS_SELECTOR              VMCS_FIELD(VMX_TYPE_GUEST, 3, VMX_ACCESS_FULL, VMX_WIDTH_16)
#define VMCS_GUEST_FS_SELECTOR              VMCS_FIELD(VMX_TYPE_GUEST, 4, VMX_ACCESS_FULL, VMX_WIDTH_16)
#define VMCS_GUEST_GS_SELECTOR              VMCS_FIELD(VMX_TYPE_GUEST, 5, VMX_ACCESS_FULL, VMX_WIDTH_16)
#define VMCS_GUEST_LDTR_SELECTOR            VMCS_FIELD(VMX_TYPE_GUEST, 6, VMX_ACCESS_FULL, VMX_WIDTH_16)
#define VMCS_GUEST_TR_SELECTOR              VMCS_FIELD(VMX_TYPE_GUEST, 7, VMX_ACCESS_FULL, VMX_WIDTH_16)
#define VMCS_GUEST_INTR_STATUS              VMCS_FIELD(VMX_TYPE_GUEST, 8, VMX_ACCESS_FULL, VMX_WIDTH_16)

//
// 16-bit host-state  (SDM H.4.2)
//
#define VMCS_HOST_ES_SELECTOR               VMCS_FIELD(VMX_TYPE_HOST, 0, VMX_ACCESS_FULL, VMX_WIDTH_16)
#define VMCS_HOST_CS_SELECTOR               VMCS_FIELD(VMX_TYPE_HOST, 1, VMX_ACCESS_FULL, VMX_WIDTH_16)
#define VMCS_HOST_SS_SELECTOR               VMCS_FIELD(VMX_TYPE_HOST, 2, VMX_ACCESS_FULL, VMX_WIDTH_16)
#define VMCS_HOST_DS_SELECTOR               VMCS_FIELD(VMX_TYPE_HOST, 3, VMX_ACCESS_FULL, VMX_WIDTH_16)
#define VMCS_HOST_FS_SELECTOR               VMCS_FIELD(VMX_TYPE_HOST, 4, VMX_ACCESS_FULL, VMX_WIDTH_16)
#define VMCS_HOST_GS_SELECTOR               VMCS_FIELD(VMX_TYPE_HOST, 5, VMX_ACCESS_FULL, VMX_WIDTH_16)
#define VMCS_HOST_TR_SELECTOR               VMCS_FIELD(VMX_TYPE_HOST, 6, VMX_ACCESS_FULL, VMX_WIDTH_16)

// ---------------------------------------------------------------------------
// 64-bit control fields  (SDM H.2.1)
// ---------------------------------------------------------------------------
#define VMCS_ADDR_IO_BITMAP_A               VMCS_FIELD(VMX_TYPE_CONTROL, 0, VMX_ACCESS_FULL, VMX_WIDTH_64)
#define VMCS_ADDR_IO_BITMAP_B               VMCS_FIELD(VMX_TYPE_CONTROL, 1, VMX_ACCESS_FULL, VMX_WIDTH_64)
#define VMCS_ADDR_MSR_BITMAP                VMCS_FIELD(VMX_TYPE_CONTROL, 2, VMX_ACCESS_FULL, VMX_WIDTH_64)
#define VMCS_ADDR_EXIT_MSR_STORE            VMCS_FIELD(VMX_TYPE_CONTROL, 3, VMX_ACCESS_FULL, VMX_WIDTH_64)
#define VMCS_ADDR_EXIT_MSR_LOAD             VMCS_FIELD(VMX_TYPE_CONTROL, 4, VMX_ACCESS_FULL, VMX_WIDTH_64)
#define VMCS_ADDR_ENTRY_MSR_LOAD            VMCS_FIELD(VMX_TYPE_CONTROL, 5, VMX_ACCESS_FULL, VMX_WIDTH_64)
#define VMCS_EXEC_VMCS_PTR                  VMCS_FIELD(VMX_TYPE_CONTROL, 6, VMX_ACCESS_FULL, VMX_WIDTH_64)
//
// v33 (P1.2): the TSC offset.  A 64-bit control field, index 8 (SDM App. H:
// 0x2010).  When PROC_USE_TSC_OFFSETTING is armed, RDTSC/RDTSCP in non-root
// return (physical TSC + TSC_OFFSET), which is how a guest WRMSR to IA32_TSC
// is honoured without ever writing the host TSC.
//
#define VMCS_CTRL_TSC_OFFSET                0x00002010
#define VMCS_EXEC_EPT_POINTER               0x0000201A   // SDM: 64-bit control, index 13
//
// 64-bit guest-state, index 8 (SDM App. H: 0x2812).  The old
// VMCS_FIELD(control, 8, ...) form encoded 0x2810, i.e. GUEST_PDPTR3 - a
// different field entirely.  Nothing referenced it, so this is a latent trap
// for the next user, not a live defect.
//
#define VMCS_GUEST_BNDCFGS                  0x00002812

//
// 64-bit read-only  (SDM H.3)
//
#define VMCS_GUEST_PHYSICAL_ADDR            VMCS_FIELD(VMX_TYPE_READ_ONLY, 0, VMX_ACCESS_FULL, VMX_WIDTH_64)

//
// 64-bit guest-state  (SDM H.4.1)
//
#define VMCS_GUEST_LINK_POINTER             VMCS_FIELD(VMX_TYPE_GUEST, 0, VMX_ACCESS_FULL, VMX_WIDTH_64)
#define VMCS_GUEST_IA32_DEBUGCTL            VMCS_FIELD(VMX_TYPE_GUEST, 1, VMX_ACCESS_FULL, VMX_WIDTH_64)
#define VMCS_GUEST_IA32_PAT                 VMCS_FIELD(VMX_TYPE_GUEST, 2, VMX_ACCESS_FULL, VMX_WIDTH_64)
#define VMCS_GUEST_IA32_EFER                VMCS_FIELD(VMX_TYPE_GUEST, 3, VMX_ACCESS_FULL, VMX_WIDTH_64)
#define VMCS_GUEST_IA32_PERF_GLOBAL_CTRL    VMCS_FIELD(VMX_TYPE_GUEST, 4, VMX_ACCESS_FULL, VMX_WIDTH_64)
#define VMCS_GUEST_PDPTR0                   VMCS_FIELD(VMX_TYPE_GUEST, 5, VMX_ACCESS_FULL, VMX_WIDTH_64)
#define VMCS_GUEST_PDPTR1                   VMCS_FIELD(VMX_TYPE_GUEST, 6, VMX_ACCESS_FULL, VMX_WIDTH_64)
#define VMCS_GUEST_PDPTR2                   VMCS_FIELD(VMX_TYPE_GUEST, 7, VMX_ACCESS_FULL, VMX_WIDTH_64)
#define VMCS_GUEST_PDPTR3                   VMCS_FIELD(VMX_TYPE_GUEST, 8, VMX_ACCESS_FULL, VMX_WIDTH_64)

//
// 64-bit host-state  (SDM H.4.2)
//
#define VMCS_HOST_IA32_PAT                  VMCS_FIELD(VMX_TYPE_HOST, 0, VMX_ACCESS_FULL, VMX_WIDTH_64)
#define VMCS_HOST_IA32_EFER                 VMCS_FIELD(VMX_TYPE_HOST, 1, VMX_ACCESS_FULL, VMX_WIDTH_64)
#define VMCS_HOST_IA32_PERF_GLOBAL_CTRL     VMCS_FIELD(VMX_TYPE_HOST, 2, VMX_ACCESS_FULL, VMX_WIDTH_64)

// ---------------------------------------------------------------------------
// 32-bit control fields  (SDM H.2.2)
// ---------------------------------------------------------------------------
#define VMCS_CTRL_PIN                       VMCS_FIELD(VMX_TYPE_CONTROL, 0, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_CTRL_PROCESSOR                 VMCS_FIELD(VMX_TYPE_CONTROL, 1, VMX_ACCESS_FULL, VMX_WIDTH_32)
//
// VM-exit controls.  Encoding verified (v33): 32-bit control field, index 6 ->
// (2 << 13) | (6 << 1) = 0x400C, which is the SDM's VM-exit control field.
// The short name "EX" is historical; it is NOT the secondary processor-based
// controls (those are VMCS_CTRL_SECONDARY_PROCESSOR = index 15 = 0x401E, and
// are never activated by this driver).
//
#define VMCS_CTRL_EX                        VMCS_FIELD(VMX_TYPE_CONTROL, 6, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_CTRL_ENTRY                     VMCS_FIELD(VMX_TYPE_CONTROL, 9, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_CTRL_EXCEPTION_BITMAP          VMCS_FIELD(VMX_TYPE_CONTROL, 2, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_CTRL_PAGE_FAULT_ERR_CODE_MASK  VMCS_FIELD(VMX_TYPE_CONTROL, 3, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_CTRL_PAGE_FAULT_ERR_CODE_MATCH VMCS_FIELD(VMX_TYPE_CONTROL, 4, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_CTRL_EXIT_MSR_STORE_COUNT      VMCS_FIELD(VMX_TYPE_CONTROL, 7, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_CTRL_EXIT_MSR_LOAD_COUNT       VMCS_FIELD(VMX_TYPE_CONTROL, 8, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_CTRL_ENTRY_MSR_LOAD_COUNT      VMCS_FIELD(VMX_TYPE_CONTROL, 10, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_CTRL_ENTRY_INTERRUPT_INFO      VMCS_FIELD(VMX_TYPE_CONTROL, 11, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_CTRL_ENTRY_EXCEPTION_ERROR     VMCS_FIELD(VMX_TYPE_CONTROL, 12, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_CTRL_ENTRY_INSTR_LENGTH        VMCS_FIELD(VMX_TYPE_CONTROL, 13, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_CTRL_TPR_THRESHOLD             VMCS_FIELD(VMX_TYPE_CONTROL, 14, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_CTRL_SECONDARY_PROCESSOR       VMCS_FIELD(VMX_TYPE_CONTROL, 15, VMX_ACCESS_FULL, VMX_WIDTH_32)

//
// 32-bit read-only data  (SDM H.3)
//
#define VMCS_RO_INSTR_ERROR                 VMCS_FIELD(VMX_TYPE_READ_ONLY, 0, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_RO_EXIT_REASON                 VMCS_FIELD(VMX_TYPE_READ_ONLY, 1, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_RO_EXIT_INTERRUPT_INFO         VMCS_FIELD(VMX_TYPE_READ_ONLY, 2, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_RO_EXIT_INTERRUPT_ERROR        VMCS_FIELD(VMX_TYPE_READ_ONLY, 3, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_RO_IDT_VECTOR_INFO             VMCS_FIELD(VMX_TYPE_READ_ONLY, 4, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_RO_IDT_VECTOR_ERROR            VMCS_FIELD(VMX_TYPE_READ_ONLY, 5, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_RO_EXIT_INSTR_LENGTH           VMCS_FIELD(VMX_TYPE_READ_ONLY, 6, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_RO_EXIT_INSTR_INFO             VMCS_FIELD(VMX_TYPE_READ_ONLY, 7, VMX_ACCESS_FULL, VMX_WIDTH_32)

//
// 32-bit guest-state  (SDM H.4.1)
//
#define VMCS_GUEST_ES_LIMIT                 VMCS_FIELD(VMX_TYPE_GUEST, 0, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_GUEST_CS_LIMIT                 VMCS_FIELD(VMX_TYPE_GUEST, 1, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_GUEST_SS_LIMIT                 VMCS_FIELD(VMX_TYPE_GUEST, 2, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_GUEST_DS_LIMIT                 VMCS_FIELD(VMX_TYPE_GUEST, 3, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_GUEST_FS_LIMIT                 VMCS_FIELD(VMX_TYPE_GUEST, 4, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_GUEST_GS_LIMIT                 VMCS_FIELD(VMX_TYPE_GUEST, 5, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_GUEST_LDTR_LIMIT               VMCS_FIELD(VMX_TYPE_GUEST, 6, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_GUEST_TR_LIMIT                 VMCS_FIELD(VMX_TYPE_GUEST, 7, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_GUEST_GDTR_LIMIT               VMCS_FIELD(VMX_TYPE_GUEST, 8, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_GUEST_IDTR_LIMIT               VMCS_FIELD(VMX_TYPE_GUEST, 9, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_GUEST_ES_ACCESS_RIGHTS         VMCS_FIELD(VMX_TYPE_GUEST, 10, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_GUEST_CS_ACCESS_RIGHTS         VMCS_FIELD(VMX_TYPE_GUEST, 11, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_GUEST_SS_ACCESS_RIGHTS         VMCS_FIELD(VMX_TYPE_GUEST, 12, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_GUEST_DS_ACCESS_RIGHTS         VMCS_FIELD(VMX_TYPE_GUEST, 13, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_GUEST_FS_ACCESS_RIGHTS         VMCS_FIELD(VMX_TYPE_GUEST, 14, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_GUEST_GS_ACCESS_RIGHTS         VMCS_FIELD(VMX_TYPE_GUEST, 15, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_GUEST_LDTR_ACCESS_RIGHTS       VMCS_FIELD(VMX_TYPE_GUEST, 16, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_GUEST_TR_ACCESS_RIGHTS         VMCS_FIELD(VMX_TYPE_GUEST, 17, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_GUEST_INTERRUPTIBILITY        VMCS_FIELD(VMX_TYPE_GUEST, 18, VMX_ACCESS_FULL, VMX_WIDTH_32)
//
// GUEST_ACTIVITY_STATE - 32-bit guest-state field, SDM H.4.1 index 19.
// Values: 0=active, 1=HLT, 2=shutdown, 3=WAIT_FOR_SIPI.  We use this
// to put a freshly-launched AP into WAIT_FOR_SIPI after the OS issues
// the first SIPI of its INIT-SIPI-SIPI wake-up sequence.
//
#define VMCS_GUEST_ACTIVITY_STATE          VMCS_FIELD(VMX_TYPE_GUEST, 19, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_GUEST_SYSENTER_CS              VMCS_FIELD(VMX_TYPE_GUEST, 21, VMX_ACCESS_FULL, VMX_WIDTH_32)
#define VMCS_GUEST_PREEMPTION_TIMER       0x0000482E   // SDM: 32-bit guest, index 23

//
// 32-bit host-state  (SDM H.4.2)
//
#define VMCS_HOST_SYSENTER_CS               VMCS_FIELD(VMX_TYPE_HOST, 0, VMX_ACCESS_FULL, VMX_WIDTH_32)

// ---------------------------------------------------------------------------
// Natural-width control fields  (SDM H.2.3)
// ---------------------------------------------------------------------------
#define VMCS_CR0_GUEST_HOST_MASK            VMCS_FIELD(VMX_TYPE_CONTROL, 0, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_CR4_GUEST_HOST_MASK            VMCS_FIELD(VMX_TYPE_CONTROL, 1, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_CR0_READ_SHADOW                VMCS_FIELD(VMX_TYPE_CONTROL, 2, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_CR4_READ_SHADOW                VMCS_FIELD(VMX_TYPE_CONTROL, 3, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)

//
// Natural-width read-only  (SDM H.3)
//
#define VMCS_EXIT_QUALIFICATION              VMCS_FIELD(VMX_TYPE_READ_ONLY, 0, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_GUEST_LINEAR_ADDR            0x0000640A   // SDM: natural-width read-only, index 5

//
// Natural-width guest-state  (SDM H.4.1)
//
#define VMCS_GUEST_CR0                      VMCS_FIELD(VMX_TYPE_GUEST, 0, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_GUEST_CR3                      VMCS_FIELD(VMX_TYPE_GUEST, 1, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_GUEST_CR4                      VMCS_FIELD(VMX_TYPE_GUEST, 2, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_GUEST_ES_BASE                  VMCS_FIELD(VMX_TYPE_GUEST, 3, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_GUEST_CS_BASE                  VMCS_FIELD(VMX_TYPE_GUEST, 4, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_GUEST_SS_BASE                  VMCS_FIELD(VMX_TYPE_GUEST, 5, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_GUEST_DS_BASE                  VMCS_FIELD(VMX_TYPE_GUEST, 6, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_GUEST_FS_BASE                  VMCS_FIELD(VMX_TYPE_GUEST, 7, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_GUEST_GS_BASE                  VMCS_FIELD(VMX_TYPE_GUEST, 8, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_GUEST_LDTR_BASE                VMCS_FIELD(VMX_TYPE_GUEST, 9, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_GUEST_TR_BASE                  VMCS_FIELD(VMX_TYPE_GUEST, 10, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_GUEST_GDTR_BASE                VMCS_FIELD(VMX_TYPE_GUEST, 11, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_GUEST_IDTR_BASE                VMCS_FIELD(VMX_TYPE_GUEST, 12, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_GUEST_DR7                      VMCS_FIELD(VMX_TYPE_GUEST, 13, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_GUEST_RSP                      VMCS_FIELD(VMX_TYPE_GUEST, 14, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_GUEST_RIP                      VMCS_FIELD(VMX_TYPE_GUEST, 15, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
//
// Name used by the exception diagnostic: on an exception exit caused by a
// fault, GUEST_RIP (VMCS encoding 0x681E) holds the address of the instruction
// that faulted.  There is no separate "exit instruction pointer" VMCS field.
//
#define VMCS_RO_EXIT_INSTRUCTION_POINTER    VMCS_GUEST_RIP
#define VMCS_GUEST_RFLAGS                   VMCS_FIELD(VMX_TYPE_GUEST, 16, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_GUEST_PENDING_DBG_EXCEPTIONS   VMCS_FIELD(VMX_TYPE_GUEST, 17, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_GUEST_SYSENTER_ESP             VMCS_FIELD(VMX_TYPE_GUEST, 18, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_GUEST_SYSENTER_EIP             VMCS_FIELD(VMX_TYPE_GUEST, 19, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)

//
// Natural-width host-state  (SDM H.4.2)
//
#define VMCS_HOST_CR0                       VMCS_FIELD(VMX_TYPE_HOST, 0, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_HOST_CR3                       VMCS_FIELD(VMX_TYPE_HOST, 1, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_HOST_CR4                       VMCS_FIELD(VMX_TYPE_HOST, 2, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_HOST_FS_BASE                   VMCS_FIELD(VMX_TYPE_HOST, 3, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_HOST_GS_BASE                   VMCS_FIELD(VMX_TYPE_HOST, 4, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_HOST_TR_BASE                   VMCS_FIELD(VMX_TYPE_HOST, 5, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_HOST_GDTR_BASE                 VMCS_FIELD(VMX_TYPE_HOST, 6, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_HOST_IDTR_BASE                 VMCS_FIELD(VMX_TYPE_HOST, 7, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_HOST_SYSENTER_ESP              VMCS_FIELD(VMX_TYPE_HOST, 8, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_HOST_SYSENTER_EIP              VMCS_FIELD(VMX_TYPE_HOST, 9, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_HOST_RSP                       VMCS_FIELD(VMX_TYPE_HOST, 10, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)
#define VMCS_HOST_RIP                       VMCS_FIELD(VMX_TYPE_HOST, 11, VMX_ACCESS_FULL, VMX_WIDTH_NATURAL)

// ---------------------------------------------------------------------------
// Exit reasons (SDM Vol. 3C, -28.2).
// ---------------------------------------------------------------------------
typedef enum {
  VmxExitReasonExceptionNmi        = 0,
  VmxExitReasonExternalInterrupt   = 1,
  VmxExitReasonTripleFault         = 2,
  VmxExitReasonInitSignal         = 3,
  VmxExitReasonSipi               = 4,
  VmxExitReasonIoSmi              = 5,
  VmxExitReasonOtherSmi           = 6,
  VmxExitReasonInterruptWindow    = 7,
  VmxExitReasonNmiWindow          = 8,
  VmxExitReasonTaskSwitch         = 9,
  VmxExitReasonCpuId              = 10,
  VmxExitReasonGetSec             = 11,
  VmxExitReasonHlt                = 12,
  VmxExitReasonInvd              = 13,
  VmxExitReasonInvlpg             = 14,
  VmxExitReasonRdpmc              = 15,
  VmxExitReasonRdtsc              = 16,
  VmxExitReasonRsm                = 17,
  VmxExitReasonVmcall             = 18,
  VmxExitReasonVmclear            = 19,
  VmxExitReasonVmlaunch           = 20,
  VmxExitReasonVmptrld            = 21,
  VmxExitReasonVmptrst            = 22,
  VmxExitReasonVmread             = 23,
  VmxExitReasonVmresume           = 24,
  VmxExitReasonVmwrite            = 25,
  VmxExitReasonVmxoff             = 26,
  VmxExitReasonVmxon              = 27,
  VmxExitReasonControlRegister    = 28,
  VmxExitReasonMovDr              = 29,
  VmxExitReasonIoInstruction      = 30,
  VmxExitReasonRdmsr              = 31,
  VmxExitReasonWrmsr              = 32,
  VmxExitReasonInvalidGuestState  = 33,
  VmxExitReasonMsrLoading         = 34,
  VmxExitReasonMwait              = 36,
  VmxExitReasonMonitorTrapFlag    = 37,
  VmxExitReasonMonitor            = 39,
  VmxExitReasonPause              = 40,
  VmxExitReasonMachineCheck       = 41,
  VmxExitReasonTprBelowThreshold  = 43,
  VmxExitReasonApicAccess         = 44,
  VmxExitReasonVirtualizedEoi      = 45,
  VmxExitReasonGdtrOrIdtr         = 46,
  VmxExitReasonLdtrOrTr           = 47,
  VmxExitReasonEptViolation       = 48,
  VmxExitReasonEptMisconfig       = 49,
  VmxExitReasonInvept             = 50,
  VmxExitReasonRdtscp            = 51,
  //
  // v33 (P2.6): exit reason 52 is the VMX-preemption timer.  The enum used to
  // carry a second name (VmxExitReasonVmxEptVpidPreempt) for the same value;
  // there is no such architectural exit reason, and a duplicate enumerator
  // invites a switch that "handles 52" in two ways.  One value, one name.
  //
  VmxExitReasonPreemptionTimer   = 52,
  VmxExitReasonInvvpid           = 53,
  VmxExitReasonWbinvd            = 54,
  VmxExitReasonXsetbv           = 55,
  VmxExitReasonApicWrite         = 56,
} VMX_EXIT_REASON;

//
// Basic exit reasons occupy bits 15:0 of the EXIT_REASON field.
//
#define VMCS_EXIT_REASON_BASIC(Reason) ((UINT16)((Reason) & 0xFFFF))

//
// CPUID feature flag helpers.
//
#define CPUID_INTEL                          0x756E6547  // "Genu"
#define CPUID_FEATURE_VMX                    BIT5
//
// MSR_IA32_FEATURE_CONTROL, _LOCK and _VMXON are provided by MdePkg's
// Register/Intel/ArchitecturalMsr.h (pulled in via <Uefi.h>).  We do
// not redefine them - doing so caused a -Werror redefinition error.
//
// The IA32_VMX_* MSR constants are likewise provided by MdePkg.
//

#define CR0_PE                               BIT0
#define CR0_EM                               BIT2       ///< XMM instruction -> #UD (SDM)
#define CR0_TS                               BIT3       ///< XMM instruction -> #NM
#define CR0_CD                               BIT30      ///< Cache disable (N1: host-owned)
#define CR0_NW                               BIT29      ///< Not-write-through (N1: host-owned)
#define CR0_PG                               BIT31

//
// IA32_EFER bits this hypervisor models.  LMA is read-only architecturally:
// hardware sets it from CR0.PG & EFER.LME, so the shadow must derive it the
// same way instead of accepting whatever the guest's WRMSR supplied.
//
#define EFER_LME                             BIT8
#define EFER_LMA                             BIT10
#define CR4_VMXE                             BIT13
#define CR4_OSFXSR                           BIT9       ///< SSE/SSE2 exceptions unmasked
#define CR4_OSXSAVE                          BIT18      ///< XSAVE enabled by OS

//
// Pin-based controls  (SDM Vol. 3C -25.6.1)
//
#define PIN_EXTERNAL_INTERRUPT_EXITING       BIT0
#define PIN_NMI_EXITING                      BIT3
//
// "Virtual NMIs" - required to enable the separate NMI-window exiting
// path.  Not used today but harmless.
//
#define PIN_VIRTUAL_NMI                     BIT5
//
// Activate VMX-preemption timer - not used.
//
#define PIN_PREEMPTION_TIMER                BIT6
//
// Process posted interrupts - not used.
//
#define PIN_PROCESS_POSTED_INTERRUPTS       BIT7
//
// IMPORTANT - INIT and SIPI exits do NOT have a pin-based enable bit.
// An INIT or SIPI delivered to a guest in VMX non-root ALWAYS causes
// a VM-exit (reasons 3 and 4 respectively) per SDM -25.5.2; the guest
// cannot suppress them.  Our dispatcher sees them unconditionally and
// implements the WAIT-FOR-SIPI state machine in VmxExit.c.
//

//
// VM-entry controls: bits that affect how INIT/SIPI exits behave.
//  - EFER save/load controls preserve guest mode transitions across VMX.
//
// Activity-state values for the guest (VMCS_GUEST_ACTIVITY_STATE,
// SDM Vol. 3C -25.4.2).  We use these when an AP is in WAIT-FOR-SIPI
// (the state an AP enters after a power-on or INIT reset, before it
// has received its first SIPI).
//
#define GUEST_ACTIVITY_ACTIVE               0x0
#define GUEST_ACTIVITY_HLT                  0x1
#define GUEST_ACTIVITY_SHUTDOWN             0x2
#define GUEST_ACTIVITY_WAIT_FOR_SIPI        0x3

//
// SIPI vector extraction.  When a SIPI exits (reason 4), the SIPI's
// vector is reported in EXIT_QUALIFICATION bits 7:0; the AP's CS:RIP
// is computed as CS = vector << 8, RIP = vector << 12.
//
#define SIPI_VECTOR_SHIFT_CS                8
#define SIPI_VECTOR_SHIFT_RIP               12
//
// Primary processor-based VM-execution controls (SDM Vol. 3C, Table 24-6).
// Bit positions verified against Intel SDM and Linux KVM's
// arch/x86/include/asm/vmx.h (CPU_BASED_* constants).
//
// CPUID has NO control bit.  CPUID is one of the instructions that cause a
// VM exit unconditionally in VMX non-root (SDM Vol. 3C, "Instructions That
// Cause VM Exits Unconditionally"), so the dispatcher already sees every
// guest CPUID and there is nothing to enable.  Two wrong defines used to
// live here and must not come back:
//
//   * PROC_CPUID_EXITING = BIT10 is wrong: primary bit 10 is MWAIT_EXITING.
//     Setting it trapped MWAIT and never trapped CPUID, so the guest saw the
//     raw VMX CPUID and the self-test took the "VMX visible" FAIL path.
//   * SEC_CPUID_EXITING = BIT0 is wrong: secondary bit 0 is
//     "virtualize APIC accesses"; the secondary controls have no CPUID bit
//     either.
//
// Neither define is referenced by code; they were documentation-grade
// errors.
//
#define PROC_INTR_WINDOW_EXITING             BIT2
#define PROC_USE_TSC_OFFSETTING              BIT3
#define PROC_HLT_EXITING                      BIT7
#define PROC_INVLPG_EXITING                   BIT9
#define PROC_MWAIT_EXITING                    BIT10
#define PROC_RDPMC_EXITING                    BIT11
#define PROC_RDTSC_EXITING                    BIT12
#define PROC_CR3_LOAD_EXITING                 BIT15
#define PROC_CR3_STORE_EXITING                BIT16
#define PROC_CR8_LOAD_EXITING                 BIT19
#define PROC_CR8_STORE_EXITING                BIT20
#define PROC_USE_TPR_SHADOW                   BIT21
#define PROC_NMI_WINDOW_EXITING               BIT22
#define PROC_MOV_DR_EXITING                   BIT23
#define PROC_UNCOND_IO_EXITING                BIT24
#define PROC_USE_IO_BITMAPS                   BIT25
// Bit 26 is reserved in the primary controls; bit 27 is MONITOR_TRAP_FLAG.
#define PROC_MONITOR_EXITING                  BIT29
#define PROC_PAUSE_EXITING                    BIT30
#define PROC_USE_MSR_BITMAPS                  BIT28
#define PROC_ACTIVATE_SECONDARY               BIT31
//
// NOTE: there is no PROC_EXCEPTION_EXITING.  The EXCEPTION_BITMAP field
// is always consulted when the VMCS is active - there is no enable bit
// for it in the primary controls.  The old `PROC_EXCEPTION_EXITING =
// BIT6` was a reserved (treated-as-1) bit; setting it was harmless but
// did not actually gate exception exits.
//

//
// Secondary processor-based VM-execution controls (SDM Vol. 3C,
// Table 24-7).  Only consulted when PROC_ACTIVATE_SECONDARY is set in
// the primary controls.
//
// This driver does not enable any secondary control, so there is no
// SEC_* define.  In particular, secondary bit 0 is "virtualize APIC
// accesses" - NOT CPUID exiting; CPUID always exits (see the note
// above).  Add a define here only for a control the code actually
// programs.
//
//
// Exception bitmap bit for #UD (vector 6).
//
#define EXCEPTION_BITMAP_UD                  (1u << 6)
#define EXCEPTION_BITMAP_GP                  (1u << 13)   // VM86 privilege transitions
#define EXCEPTION_BITMAP_PF                  (1u << 14)   // page fault (diagnostic)

//
// VM-entry interruption-information field format (SDM Vol. 3C -28.2.4).
//
#define VM_ENTRY_INTR_VALID                  BIT31
#define VM_ENTRY_INTR_TYPE_SW                0x6

//
// VMCS launch state values returned by VMPTRST / encoded by the CPU.
//
#define VMCS_STATE_CLEAR                     0
#define VMCS_STATE_LAUNCHED                  1

//
// Alignment requirement for VMXON region and VMCS.
//
#define VMCS_ALIGNMENT                       4096

//
// IA-32e mode long-mode entry bit in VM-entry controls.
//
#define VM_ENTRY_LONG_MODE                   BIT9
#define VM_ENTRY_LOAD_IA32_EFER              BIT15
#define VM_EXIT_SAVE_IA32_EFER               BIT20
#define VM_EXIT_LOAD_IA32_EFER               BIT21

#endif // __VMX_H__