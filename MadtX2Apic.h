/** @file
  MADT rewrite: advertise Local x2APIC structures instead of the xAPIC ones.
**/
#ifndef SSE42HV_MADT_X2APIC_H
#define SSE42HV_MADT_X2APIC_H

#include <Uefi.h>

EFI_STATUS  Sse42HvMadtExposeX2Apic (OUT UINT32 *Converted, OUT UINT8 **NewMadt);
EFI_STATUS  Sse42HvMadtVerify        (OUT UINT32 *Type9, OUT UINT32 *Type0);

#endif
