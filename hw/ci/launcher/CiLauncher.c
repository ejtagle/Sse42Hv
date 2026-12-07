/** @file
  CI-only launcher for the OVMF rig (see docs/CI.md).

  This is NOT part of the product and is never built into a shipped image.  It
  exists so the rig can exercise the driver's ExitBootServices handoff without
  a proprietary OS payload:

    1. OVMF dispatches Sse42HvDxe (Depex: CPU arch protocol) and the driver
       runs its KAT, VMX bring-up, MADT work and S3 policy pass.
    2. OVMF dispatches this driver (Depex: gSse42HvProtocolGuid, which the
       hypervisor driver installs).  Its entry point only registers a
       ReadyToBoot notification and returns, so the firmware still runs its
       normal BDS/ReadyToBoot path - including the driver's own ReadyToBoot
       callback, which finalises the ACPI tables and the S3 policy.
    3. The ReadyToBoot callback does NOT call ExitBootServices directly.
       EDK II's event signal queue is LIFO (CoreSignalEvent inserts at the
       head), so a notification registered later - this one - runs BEFORE the
       driver's, and calling ExitBootServices there starves the driver's ACPI/
       S3 policy pass (measured: the launch gate then refuses with "ACPI
       sleep state is UNTRUSTED").  Instead the callback arms a 10 ms timer;
       the timer notification runs only after the whole ReadyToBoot dispatch
       (including the driver's callback) has drained, and that is where
       ExitBootServices is called.
    4. ExitBootServices enters the driver's wrapper, which VMLAUNCHes the BSP;
       the firmware implementation then retires boot services.  From that
       point on this code is a *guest*: it uses CPU instructions and COM1 port
       I/O only - no boot services, no protocol calls, no allocations - and it
       never returns to BDS, because boot services are gone.

  Everything is bounded and the final state is a halt, so the workflow kills
  Bochs after the completion marker appears.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Guid/EventGroup.h>

#define CI_COM1_BASE  0x3F8

STATIC EFI_HANDLE  mImageHandle = NULL;

//
// One-shot timer used to defer the handoff until after every ReadyToBoot
// notification (the driver's included) has run.  See the file comment.
//
STATIC EFI_EVENT  mHandoffTimer = NULL;

/**
  Write one byte to COM1, polling LSR.THRE with a bounded spin.

  Safe before and after ExitBootServices: it is port I/O only, which is what
  the hypervisor is there to virtualise.  A missing UART cannot hang the rig.
**/
STATIC
VOID
CiPutC (
  IN CHAR8  C
  )
{
  UINTN  Spin;

  for (Spin = 0; Spin < 100000; Spin++) {
    if ((IoRead8 (CI_COM1_BASE + 5) & 0x20) != 0) {
      break;
    }
  }

  IoWrite8 (CI_COM1_BASE, (UINT8)C);
}

STATIC
VOID
CiPuts (
  IN CONST CHAR8  *S
  )
{
  while (*S != '\0') {
    if (*S == '\n') {
      CiPutC ('\r');
    }
    CiPutC (*S++);
  }
}

STATIC
VOID
CiPutHex (
  IN UINT64  Value
  )
{
  STATIC CONST CHAR8  Hex[] = "0123456789ABCDEF";
  UINTN               Index;

  CiPuts ("0x");
  for (Index = 0; Index < 16; Index++) {
    CiPutC (Hex[(Value >> ((15 - Index) * 4)) & 0xF]);
  }
}

/**
  A line the workflow greps for.  The "CI-LAUNCHER:" prefix makes it
  impossible to confuse with driver or firmware output.
**/
STATIC
VOID
CiMark (
  IN CONST CHAR8  *What
  )
{
  CiPuts ("CI-LAUNCHER: ");
  CiPuts (What);
  CiPuts ("\n");
}

/**
  Leave boot services, retrying the GetMemoryMap/ExitBootServices pair when
  the firmware reports that the map key changed (the UEFI-required loop).
**/
STATIC
EFI_STATUS
CiExitBootServices (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       MapSize;
  UINTN       MapKey;
  UINTN       DescriptorSize;
  UINT32      DescriptorVersion;
  UINTN       Attempt;
  VOID        *Map;

  Map = NULL;

  for (Attempt = 0; Attempt < 16; Attempt++) {
    MapSize = 0;
    Status  = gBS->GetMemoryMap (
                     &MapSize,
                     Map,
                     &MapKey,
                     &DescriptorSize,
                     &DescriptorVersion
                     );
    if (Status == EFI_BUFFER_TOO_SMALL) {
      MapSize += 8 * DescriptorSize;
      if (Map != NULL) {
        FreePool (Map);
      }

      Map = AllocatePool (MapSize);
      if (Map == NULL) {
        return EFI_OUT_OF_RESOURCES;
      }

      Status = gBS->GetMemoryMap (
                      &MapSize,
                      Map,
                      &MapKey,
                      &DescriptorSize,
                      &DescriptorVersion
                      );
    }

    if (EFI_ERROR (Status)) {
      if (Map != NULL) {
        FreePool (Map);
      }

      return Status;
    }

    Status = gBS->ExitBootServices (mImageHandle, MapKey);
    if (!EFI_ERROR (Status)) {
      return EFI_SUCCESS;
    }
  }

  if (Map != NULL) {
    FreePool (Map);
  }

  return Status;
}

STATIC
VOID
EFIAPI
CiHandoff (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  );

/**
  ReadyToBoot notification.  Arms a one-shot timer instead of calling
  ExitBootServices here: EDK II signals event notifications LIFO, so this
  notification runs before the driver's, and an immediate ExitBootServices
  would starve the driver's ACPI/S3 policy pass.
**/
STATIC
VOID
EFIAPI
CiReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_STATUS  Status;

  CiMark ("ReadyToBoot - arming the deferred handoff (one timer tick)");

  Status = gBS->SetTimer (mHandoffTimer, TimerRelative, 10 * 1000 * 10);
  if (EFI_ERROR (Status)) {
    //
    // Fail safe rather than hang: if the timer cannot be armed, take the old
    // path.  The driver may then refuse the launch, which is exactly what the
    // assertion is for.
    //
    CiMark ("FAIL handoff-timer, falling back to an immediate handoff");
    CiHandoff (NULL, NULL);
  }
}

/**
  Deferred handoff: the OS-loader-equivalent point.  Runs from a timer, i.e.
  after the whole ReadyToBoot notification queue has drained, so the driver's
  own ReadyToBoot callback has finalised the ACPI/S3 state the deferred launch
  gate checks.  This function never returns.
**/
STATIC
VOID
EFIAPI
CiHandoff (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_STATUS  Status;
  UINT32      Eax;
  UINT32      Ebx;
  UINT32      Ecx;
  UINT32      Edx;
  UINTN       Round;

  if (Event != NULL) {
    gBS->SetTimer (Event, TimerCancel, 0);
  }

  CiMark ("ReadyToBoot - calling ExitBootServices (this triggers VMLAUNCH)");

  Status = CiExitBootServices ();
  if (EFI_ERROR (Status)) {
    CiPuts ("CI-LAUNCHER: ExitBootServices FAILED, status=");
    CiPutHex ((UINT64)Status);
    CiPuts ("\n");
    CiMark ("FAIL exit-boot-services");
    CpuDeadLoop ();
  }

  //
  // If this line is reached, the driver's ExitBootServices wrapper returned
  // without a hard failure.  The wrapper logs whether VMLAUNCH succeeded; the
  // workflow checks that line and the markers below.
  //
  CiMark ("ExitBootServices returned");

  //
  // Bounded "guest workload".  Each CPUID is a VM exit that the driver has to
  // emulate; leaf 0x40000000 is the hypervisor-vendor leaf this driver adds.
  // The exact EBX/ECX/EDX values (Sse42HvDxe) prove the guest is really
  // running under the hypervisor rather than on bare metal after a failed
  // VMLAUNCH.
  //
  for (Round = 0; Round < 8; Round++) {
    AsmCpuid (0x40000000, &Eax, &Ebx, &Ecx, &Edx);
    if (Round == 0) {
      CiPuts ("CI-LAUNCHER: guest CPUID.40000000H eax=");
      CiPutHex ((UINT64)Eax);
      CiPuts (" ebx=");
      CiPutHex ((UINT64)Ebx);
      CiPuts (" ecx=");
      CiPutHex ((UINT64)Ecx);
      CiPuts (" edx=");
      CiPutHex ((UINT64)Edx);
      CiPuts ("\n");
    }

    AsmCpuid (0x00000000, &Eax, &Ebx, &Ecx, &Edx);
    (VOID)AsmReadTsc ();
  }

  CiMark ("guest workload done - halting");

  //
  // No more output and no boot services.  The workflow kills Bochs once it has
  // read the line above; an infinite loop here is the guest's final state.
  //
  CpuDeadLoop ();
}

/**
  Entry point.  Runs as a DXE driver after Sse42HvDxe installed its protocol.
  It only arms the ReadyToBoot notification and returns; the work happens at
  ReadyToBoot, in the same phase an OS loader would call ExitBootServices.

  @param[in] ImageHandle  Standard UEFI image handle.
  @param[in] SystemTable  Standard UEFI system table (unused).

  @retval EFI_SUCCESS  The notification is armed.
  @retval other        CreateEventEx failed; the workflow will miss markers.
**/
EFI_STATUS
EFIAPI
CiLauncherEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  EFI_EVENT   Event;

  mImageHandle = ImageHandle;

  CiMark ("DXE driver entry reached (driver protocol is installed)");

  Status = gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  CiHandoff,
                  NULL,
                  &mHandoffTimer
                  );
  if (EFI_ERROR (Status)) {
    CiPuts ("CI-LAUNCHER: CreateEvent(handoff timer) FAILED, status=");
    CiPutHex ((UINT64)Status);
    CiPuts ("\n");
    CiMark ("FAIL handoff-timer-create");
    return Status;
  }

  Event  = NULL;
  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  CiReadyToBoot,
                  NULL,
                  &gEfiEventReadyToBootGuid,
                  &Event
                  );
  if (EFI_ERROR (Status)) {
    CiPuts ("CI-LAUNCHER: CreateEventEx(ReadyToBoot) FAILED, status=");
    CiPutHex ((UINT64)Status);
    CiPuts ("\n");
    CiMark ("FAIL ready-to-boot-hook");
    return Status;
  }

  CiMark ("ReadyToBoot notification armed");
  return EFI_SUCCESS;
}
