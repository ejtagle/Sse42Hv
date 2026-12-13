/** @file
  The hypervisor's refusal record: implementation and publication.

  See Sse42HvRefusal.h for why this exists and why the record lives outside the
  image.  This file owns the one record, allocates it before the CPU gate and
  publishes it (once) on a handle of its own the moment the driver refuses.

  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include "Sse42HvRefusal.h"

extern EFI_GUID  gSse42HvRefusalProtocolGuid;

//
// One record per boot.  Runtime pool, because the image is unloaded by
// StartImage() after a failed entry point; the protocol's interface pointer
// must not point into freed pages.
//
STATIC SSE42HV_REFUSAL  *mRefusalRecord;
STATIC EFI_HANDLE        mRefusalHandle;
STATIC BOOLEAN           mRefusalPublished;
//
// Publishing is only legal while boot services are usable.  The deferred launch
// runs inside ExitBootServices and is deliberately allocation-free, so the
// record there is filled and logged but never installed.
//
STATIC BOOLEAN           mRefusalArmed;

/**
  Allocate the record.  Called before the CPU gate, so a later allocation
  failure has no bearing on the refusal path.
**/
VOID
Sse42HvRefusalInit (
  VOID
  )
{
  if (mRefusalRecord != NULL) {
    return;
  }

  mRefusalRecord = AllocateRuntimeZeroPool (sizeof (*mRefusalRecord));
  if (mRefusalRecord == NULL) {
    DEBUG ((
      DEBUG_ERROR,
      "[Sse42Hv] refusal record: no runtime pool - the boot menu will only see "
      "the returned status\n"
      ));
    return;
  }

  mRefusalRecord->Signature = SSE42HV_REFUSAL_SIGNATURE;
  mRefusalRecord->Version   = SSE42HV_REFUSAL_VERSION;
  mRefusalArmed             = TRUE;
}

/**
  Stop publishing records (the deferred-launch path; see the header).
**/
VOID
Sse42HvRefusalDisarm (
  VOID
  )
{
  mRefusalArmed = FALSE;
}

/**
  Fill the record and publish it.  The FIRST refusal wins: a later one is a
  consequence of the first, and overwriting it would hide the cause.
**/
STATIC
VOID
Sse42HvRefuseV (
  IN UINT32       Stage,
  IN CONST CHAR8  *StageName,
  IN EFI_STATUS   Status,
  IN UINT64       Value0,
  IN UINT64       Value1,
  IN UINT64       Value2,
  IN UINT64       Value3,
  IN UINT32       Step,
  IN UINT32       StepCount,
  IN UINT32       Failed,
  IN CONST CHAR8  *Format,
  IN VA_LIST      Marker
  )
{
  EFI_STATUS  PublishStatus;

  if (mRefusalRecord == NULL) {
    return;
  }

  if (mRefusalRecord->Detail[0] != '\0') {
    return;                           // first refusal wins
  }

  mRefusalRecord->Stage     = Stage;
  mRefusalRecord->Status    = Status;
  mRefusalRecord->Value0    = Value0;
  mRefusalRecord->Value1    = Value1;
  mRefusalRecord->Value2    = Value2;
  mRefusalRecord->Value3    = Value3;
  mRefusalRecord->Step      = Step;
  mRefusalRecord->StepCount = StepCount;
  mRefusalRecord->Failed    = Failed;

  AsciiSPrint (mRefusalRecord->StageName, sizeof (mRefusalRecord->StageName),
               "%a", StageName);
  AsciiVSPrint (mRefusalRecord->Detail, sizeof (mRefusalRecord->Detail),
                Format, Marker);

  DEBUG ((
    DEBUG_ERROR,
    "[Sse42Hv] REFUSAL: stage=%a step=%u/%u failed=%u status=%r "
    "v0=0x%lx v1=0x%lx v2=0x%lx v3=0x%lx: %a\n",
    mRefusalRecord->StageName,
    Step,
    StepCount,
    Failed,
    Status,
    Value0,
    Value1,
    Value2,
    Value3,
    mRefusalRecord->Detail
    ));

  if (mRefusalPublished || !mRefusalArmed) {
    return;
  }

  PublishStatus = gBS->InstallProtocolInterface (
                         &mRefusalHandle,
                         &gSse42HvRefusalProtocolGuid,
                         EFI_NATIVE_INTERFACE,
                         mRefusalRecord
                         );
  if (EFI_ERROR (PublishStatus)) {
    DEBUG ((
      DEBUG_ERROR,
      "[Sse42Hv] refusal record: InstallProtocolInterface failed: %r - the boot "
      "menu will only see the status\n",
      PublishStatus
      ));
    return;
  }

  mRefusalPublished = TRUE;
  DEBUG ((
    DEBUG_ERROR,
    "[Sse42Hv] refusal record published (stage %u) - the boot menu can now name "
    "the reason\n",
    Stage
    ));
}

/**
  Record a refusal with no extra values or step information.
**/
VOID
Sse42HvRefuse (
  IN UINT32       Stage,
  IN CONST CHAR8  *StageName,
  IN EFI_STATUS   Status,
  IN CONST CHAR8  *Format,
  ...
  )
{
  VA_LIST  Marker;

  VA_START (Marker, Format);
  Sse42HvRefuseV (Stage, StageName, Status, 0, 0, 0, 0, 0, 0, 0, Format, Marker);
  VA_END (Marker);
}

/**
  Record a refusal with the raw facts and the step that failed.
**/
VOID
Sse42HvRefuseEx (
  IN UINT32       Stage,
  IN CONST CHAR8  *StageName,
  IN EFI_STATUS   Status,
  IN UINT64       Value0,
  IN UINT64       Value1,
  IN UINT64       Value2,
  IN UINT64       Value3,
  IN UINT32       Step,
  IN UINT32       StepCount,
  IN UINT32       Failed,
  IN CONST CHAR8  *Format,
  ...
  )
{
  VA_LIST  Marker;

  VA_START (Marker, Format);
  Sse42HvRefuseV (Stage, StageName, Status, Value0, Value1, Value2, Value3,
                  Step, StepCount, Failed, Format, Marker);
  VA_END (Marker);
}
