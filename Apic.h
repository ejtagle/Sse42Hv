/** @file
  x2APIC virtualization: MSR 0x800-0x8FF forwarded to the real local APIC.
**/

#ifndef SSE42HV_APIC_H
#define SSE42HV_APIC_H

#include <Uefi.h>

UINTN       ApicMmioBase      (VOID);
UINT64      ApicGetBaseMsr    (VOID);
VOID        ApicSetBaseMsr    (IN UINT64 Value);
VOID        ApicLockX2ApicPlatform (VOID);
BOOLEAN     ApicX2ApicPlatformLocked (VOID);
BOOLEAN     ApicX2ApicMode    (VOID);
VOID        ApicSetX2ApicMode (IN BOOLEAN On);
BOOLEAN     ApicIsX2ApicMsr   (IN UINT32 Msr);
EFI_STATUS  ApicMsrRead       (IN UINT32 Msr, OUT UINT64 *Value);
EFI_STATUS  ApicMsrWrite      (IN UINT32 Msr, IN UINT64 Value);
EFI_STATUS  ApicSendInitIpi   (IN UINT32 DestApicId);
EFI_STATUS  ApicSendSipi      (IN UINT32 DestApicId, IN UINT8 Vector);
EFI_STATUS  ApicSelfTest      (OUT UINT32 *Failures);

#endif // SSE42HV_APIC_H
