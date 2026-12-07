/** @file
  Test-only probe payload for the Sse42Hv boot image.

  The release probe (hw/release/probe_bootusb.py) copies this application to
  \EFI\grub\grubx64.efi in a throw-away copy of the built image.  The boot
  manager enumerates it as an ordinary candidate, boots it after the menu
  timeout, and this application prints the marker the probe asserts on and
  returns.  That is the only way to prove the menu's select -> LoadImage ->
  StartImage path without shipping a real OS loader.

  It is never part of the released image: mk_bootusb.py only puts the boot
  manager, the hypervisor and the DUET firmware volume on the volume.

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

/**
  Print the marker on ConOut and COM1 and return.  Returning (instead of
  halting) is deliberate: the boot manager sees the returned status and
  re-arms its menu, which the probe asserts too.
**/
EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage;
  CHAR16                     *Text;
  CHAR8                      Ascii[96];
  UINTN                      Index;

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

  PayloadPuts ("SSE42HV-PROBE-PAYLOAD: started");
  if (Ascii[0] != '\0') {
    PayloadPuts ("SSE42HV-PROBE-PAYLOAD: file path as loaded:");
    PayloadPuts (Ascii);
  }

  if ((SystemTable != NULL) && (SystemTable->ConOut != NULL)) {
    if (Ascii[0] != '\0') {
      SystemTable->ConOut->OutputString (SystemTable->ConOut, L"\r\nSSE42HV-PROBE-PAYLOAD: started\r\n");
    }
  }

  PayloadPuts ("SSE42HV-PROBE-PAYLOAD: returning to the boot manager");

  return EFI_SUCCESS;
}
