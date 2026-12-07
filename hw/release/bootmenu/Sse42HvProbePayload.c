/** @file
  Test-only probe payload for the Sse42Hv boot image.

  The release probe (hw/release/probe_bootusb.py) copies this application to
  \shellx64.efi in a throw-away copy of the image.  The boot manager enumerates
  it as an ordinary candidate, boots it after the menu timeout, and this
  application proves the two things the image exists for:

    1. that a menu selection really goes through LoadImage + StartImage (the
       markers below appear only if the boot manager started this file);
    2. that the hypervisor's deferred launch still fires for a menu-driven
       chain: this application calls ExitBootServices, and the hypervisor's
       ExitBootServices wrapper VMLAUNCHes the BSP inside that call.  After it
       returns we are a GUEST, so a CPUID for the hypervisor vendor leaf
       0x40000000 must report "Sse42HvDxe" - a value that only the
       hypervisor's emulated CPUID produces.

  It is never part of the released image: mk_bootusb.py only puts the boot
  manager, the hypervisor and the DUET firmware volume on the volume.

  After ExitBootServices there are no boot services: everything below that
  line uses CPU instructions and COM1 port I/O only, exactly like the CI
  launcher in hw/ci/launcher/CiLauncher.c.

  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/DevicePathLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include <Protocol/LoadedImage.h>

#define PAYLOAD_COM1_BASE  0x3F8
#define PAYLOAD_EBS_TRIES  16

STATIC
VOID
PayloadPutC (
  IN CHAR8  C
  )
{
  UINTN  Spin;

  for (Spin = 0; Spin < 20000; Spin++) {
    if ((IoRead8 (PAYLOAD_COM1_BASE + 5) & 0x20) != 0) {
      break;
    }
  }

  IoWrite8 (PAYLOAD_COM1_BASE, (UINT8)C);
}

STATIC
VOID
PayloadPuts (
  IN CONST CHAR8  *Text
  )
{
  UINTN  Index;

  for (Index = 0; Text[Index] != '\0'; Index++) {
    if (Text[Index] == '\n') {
      PayloadPutC ('\r');
    }

    PayloadPutC (Text[Index]);
  }

  PayloadPutC ('\r');
  PayloadPutC ('\n');
}

STATIC
VOID
PayloadPutHex (
  IN UINT64  Value
  )
{
  STATIC CONST CHAR8  Hex[] = "0123456789ABCDEF";
  UINTN               Index;

  PayloadPuts ("0x");
  for (Index = 0; Index < 16; Index++) {
    PayloadPutC (Hex[(Value >> ((15 - Index) * 4)) & 0xF]);
  }
}

/**
  Leave boot services, retrying the GetMemoryMap/ExitBootServices pair when the
  firmware reports that the map key changed (the UEFI-required loop).  The
  hypervisor's ExitBootServices wrapper runs inside the successful call and
  VMLAUNCHes the BSP there.
**/
STATIC
EFI_STATUS
PayloadExitBootServices (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_STATUS  Status;
  UINTN       MapSize;
  UINTN       MapKey;
  UINTN       DescriptorSize;
  UINT32      DescriptorVersion;
  UINTN       Attempt;
  VOID        *Map;

  Map    = NULL;
  Status = EFI_NOT_READY;

  for (Attempt = 0; Attempt < PAYLOAD_EBS_TRIES; Attempt++) {
    MapSize = 0;
    Status  = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescriptorSize, &DescriptorVersion);
    if (Status == EFI_BUFFER_TOO_SMALL) {
      MapSize += 8 * DescriptorSize;
      if (Map != NULL) {
        FreePool (Map);
      }

      Map = AllocatePool (MapSize);
      if (Map == NULL) {
        return EFI_OUT_OF_RESOURCES;
      }

      Status = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescriptorSize, &DescriptorVersion);
    }

    if (EFI_ERROR (Status)) {
      break;
    }

    Status = gBS->ExitBootServices (ImageHandle, MapKey);
    if (!EFI_ERROR (Status)) {
      return EFI_SUCCESS;
    }
  }

  return Status;
}

/**
  Print the markers, prove the menu started this image, then hand the machine
  over exactly where an OS loader would and prove the hypervisor took it.
**/
EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage;
  EFI_STATUS                 Status;
  CHAR16                     *Text;
  CHAR8                      Ascii[96];
  UINTN                      Index;
  UINT32                     Eax;
  UINT32                     Ebx;
  UINT32                     Ecx;
  UINT32                     Edx;

  LoadedImage = NULL;
  Text        = NULL;
  Ascii[0]    = '\0';

  if (!EFI_ERROR (gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&LoadedImage)) &&
      (LoadedImage != NULL) && (LoadedImage->FilePath != NULL))
  {
    Text = ConvertDevicePathToText (LoadedImage->FilePath, FALSE, FALSE);
    if (Text != NULL) {
      for (Index = 0; (Index + 1 < sizeof (Ascii)) && (Text[Index] != L'\0'); Index++) {
        Ascii[Index] = (CHAR8)((Text[Index] < 0x80) ? Text[Index] : L'?');
      }

      Ascii[Index] = '\0';
      FreePool (Text);
    }
  }

  PayloadPuts ("SSE42HV-PROBE-PAYLOAD: started (the boot menu started this image)");
  if (Ascii[0] != '\0') {
    PayloadPuts ("SSE42HV-PROBE-PAYLOAD: file path as loaded:");
    PayloadPuts (Ascii);
  }

  if ((SystemTable != NULL) && (SystemTable->ConOut != NULL)) {
    SystemTable->ConOut->OutputString (
                           SystemTable->ConOut,
                           L"\r\nSSE42HV-PROBE-PAYLOAD: started - calling ExitBootServices\r\n"
                           );
  }

  PayloadPuts ("SSE42HV-PROBE-PAYLOAD: calling ExitBootServices (the hypervisor's deferred VMLAUNCH is inside this call)");

  Status = PayloadExitBootServices (ImageHandle);

  //
  // From here on there are no boot services: CPU instructions and port I/O.
  //
  PayloadPuts ("SSE42HV-PROBE-PAYLOAD: ExitBootServices returned");
  if (EFI_ERROR (Status)) {
    PayloadPuts ("SSE42HV-PROBE-PAYLOAD: ExitBootServices FAILED");
    PayloadPutHex ((UINT64)Status);
    CpuDeadLoop ();
  }

  AsmCpuid (0x40000000, &Eax, &Ebx, &Ecx, &Edx);
  PayloadPuts ("SSE42HV-PROBE-PAYLOAD: guest CPUID.40000000H eax=");
  PayloadPutHex ((UINT64)Eax);
  PayloadPuts ("SSE42HV-PROBE-PAYLOAD: guest CPUID.40000000H ebx=");
  PayloadPutHex ((UINT64)Ebx);
  PayloadPuts ("SSE42HV-PROBE-PAYLOAD: guest CPUID.40000000H ecx=");
  PayloadPutHex ((UINT64)Ecx);
  PayloadPuts ("SSE42HV-PROBE-PAYLOAD: guest CPUID.40000000H edx=");
  PayloadPutHex ((UINT64)Edx);

  //
  // "Sse42HvDxe" = 53 65 53 34 32 48 76 44 78 65 over EBX:ECX:EDX.
  //
  if ((Ebx == 0x34657353) && (Ecx == 0x44764832) && (Edx == 0x00006578)) {
    PayloadPuts ("SSE42HV-PROBE-PAYLOAD: HYPERVISOR GUEST CONFIRMED (CPUID vendor Sse42HvDxe)");
  } else {
    PayloadPuts ("SSE42HV-PROBE-PAYLOAD: HYPERVISOR GUEST NOT CONFIRMED - this is not the driver's vCPU");
  }

  PayloadPuts ("SSE42HV-PROBE-PAYLOAD: halting (the workflow stops Bochs on this marker)");
  CpuDeadLoop ();

  return EFI_SUCCESS;
}
