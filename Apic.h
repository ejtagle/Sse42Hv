/** @file
  x2APIC virtualization: MSR 0x800-0x8FF forwarded to the real local APIC.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef SSE42HV_APIC_H
#define SSE42HV_APIC_H

#include <Uefi.h>

UINTN       ApicMmioBase      (VOID);
UINT64      ApicGetBaseMsr    (VOID);
VOID        ApicSetBaseMsr    (IN UINT64 Value);
VOID        ApicLockX2ApicPlatform (VOID);
VOID        ApicPublishVirtualPlatform (VOID);
BOOLEAN     ApicX2ApicPlatformLocked (VOID);
BOOLEAN     ApicX2ApicMode    (VOID);
VOID        ApicSetX2ApicMode (IN BOOLEAN On);
BOOLEAN     ApicIsX2ApicMsr   (IN UINT32 Msr);
EFI_STATUS  ApicMsrRead       (IN UINT32 Msr, OUT UINT64 *Value);
EFI_STATUS  ApicMsrWrite      (IN UINT32 Msr, IN UINT64 Value);
UINT32      ApicX2ApicLdr     (IN UINT32 ApicId);
UINT32      ApicCpuApicId     (IN UINTN Cpu);
UINTN       ApicIcrTargetMask (IN UINT64 IcrValue, IN UINTN Sender, OUT UINT64 *TargetMask);
UINT64      ApicGetIpiDropped (VOID);
EFI_STATUS  ApicSendInitIpi   (IN UINT32 DestApicId);
EFI_STATUS  ApicSendSipi      (IN UINT32 DestApicId, IN UINT8 Vector);
EFI_STATUS  ApicSelfTest      (OUT UINT32 *Failures);
VOID        ApicTraceAccess   (IN UINT32 Msr, IN BOOLEAN Write, IN UINT64 Value, IN UINT64 Rip);
VOID        ApicTraceDump     (VOID);
VOID        ApicTraceLine     (VOID);
VOID        MsrTraceHot       (IN UINT32 Msr, IN BOOLEAN Write, IN UINT64 Rip);
VOID        MsrTraceLine      (VOID);

#endif // SSE42HV_APIC_H
