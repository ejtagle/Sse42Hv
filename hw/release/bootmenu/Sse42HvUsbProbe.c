/** @file
  Read-only USB host-controller probe and the native-stack claim path.

  The probe reads PCI configuration space only.  That is deliberate: reading
  USBLEGSUP / USB_LEGKEY does not take ownership, so the [D] screen can say
  whether the BIOS currently owns the controllers without risking the INT 13h
  path the menu booted through.

  Sse42HvUsbNativeClaim() is the one-way door.  It installs the policy protocol
  the native drivers are depex-gated on, lets the DXE dispatcher load them and
  connects them to the PCI controllers.  From the moment the EHCI driver wins
  USBLEGSUP the BIOS's SMM handler stops emulating USB and the INT 13h USB path
  is gone for this boot.  A reboot restores it because POST re-establishes the
  emulation; nothing here pretends ownership can be handed back at runtime.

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

#include <IndustryStandard/Pci22.h>
#include <Protocol/BlockIo.h>
#include <Protocol/PciIo.h>
#include <Pi/PiDxeCis.h>
#include <Guid/DxeServices.h>

#include "Sse42HvUsbProbe.h"

STATIC EFI_GUID  mUsbNativePolicyGuid = SSE42HV_USB_NATIVE_POLICY_PROTOCOL_GUID;

/**
  Return TRUE when the PCI class code is a USB host controller this probe and
  the native stack understand (UHCI, OHCI, EHCI or XHCI).
**/
STATIC
BOOLEAN
UsbProgInterfaceSupported (
  IN UINT8  ProgInterface
  )
{
  return (BOOLEAN)((ProgInterface == 0x00) ||   // UHCI
                   (ProgInterface == 0x10) ||   // OHCI
                   (ProgInterface == 0x20) ||   // EHCI
                   (ProgInterface == 0x30));    // XHCI
}

/**
  Collect every USB host controller on the PCI bus and its legacy-ownership
  state.  PCI config space is only READ here.

  @param  List  Caller-provided array.
  @param  Max   Number of entries in List.

  @return The number of controllers written to List.
**/
UINTN
Sse42HvUsbProbeCollect (
  OUT SSE42HV_USB_CONTROLLER  *List,
  IN  UINTN                   Max
  )
{
  EFI_HANDLE           *Handles;
  UINTN                Count;
  UINTN                Index;
  UINTN                Found;
  EFI_PCI_IO_PROTOCOL  *PciIo;
  PCI_TYPE00           Pci;
  UINT32               Bar;
  UINT32               HccParams;
  UINT32               ExtendCap;
  UINT32               Value;
  UINT16               Value16;

  if ((List == NULL) || (Max == 0)) {
    return 0;
  }

  ZeroMem (List, sizeof (*List) * Max);

  Handles = NULL;
  Count   = 0;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiPciIoProtocolGuid, NULL, &Count, &Handles))) {
    return 0;
  }

  Found = 0;
  for (Index = 0; (Index < Count) && (Found < Max); Index++) {
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiPciIoProtocolGuid, (VOID **)&PciIo))) {
      continue;
    }

    if (EFI_ERROR (PciIo->Pci.Read (PciIo, EfiPciIoWidthUint32, 0, sizeof (Pci) / sizeof (UINT32), &Pci))) {
      continue;
    }

    if ((Pci.Hdr.ClassCode[2] != PCI_CLASS_SERIAL) ||
        (Pci.Hdr.ClassCode[1] != PCI_CLASS_SERIAL_USB) ||
        !UsbProgInterfaceSupported (Pci.Hdr.ClassCode[0]))
    {
      continue;
    }

    List[Found].Present = TRUE;
    List[Found].VendorId = Pci.Hdr.VendorId;
    List[Found].DeviceId = Pci.Hdr.DeviceId;
    List[Found].ProgInterface = Pci.Hdr.ClassCode[0];
    List[Found].Segment = 0;
    List[Found].Bus = 0;
    List[Found].Device = 0;
    List[Found].Function = 0;
    if (EFI_ERROR (PciIo->GetLocation (
                            PciIo,
                            &List[Found].Segment,
                            &List[Found].Bus,
                            &List[Found].Device,
                            &List[Found].Function
                            )))
    {
      List[Found].Segment = 0;
      List[Found].Bus = 0;
      List[Found].Device = 0;
      List[Found].Function = 0;
    }

    //
    // UHCI's BAR is I/O space in BAR4 (offset 0x20); the others are MMIO in
    // BAR0 (offset 0x10).
    //
    Bar = 0;
    if (List[Found].ProgInterface == 0x00) {
      if (!EFI_ERROR (PciIo->Pci.Read (PciIo, EfiPciIoWidthUint32, 0x20, 1, &Bar))) {
        Bar &= ~(UINT32)0x1F;
      }
    } else {
      if (!EFI_ERROR (PciIo->Pci.Read (PciIo, EfiPciIoWidthUint32, 0x10, 1, &Bar))) {
        Bar &= ~(UINT32)0x0F;
      }
    }

    List[Found].Bar = Bar;

    if (List[Found].ProgInterface == 0x20) {
      //
      // EHCI: HCCPARAMS.EECP is the USBLEGSUP offset.  Read the capability
      // register through the memory BAR, then the legacy registers through
      // PCI config space.  Both are reads.
      //
      HccParams = 0;
      if (!EFI_ERROR (PciIo->Mem.Read (PciIo, EfiPciIoWidthUint32, 0, 0x08, 1, &HccParams))) {
        ExtendCap = (HccParams >> 8) & 0xFF;
        if (ExtendCap != 0) {
          if (!EFI_ERROR (PciIo->Pci.Read (PciIo, EfiPciIoWidthUint32, ExtendCap, 1, &Value)) &&
              (Value != 0xFFFFFFFF))
          {
            List[Found].HasEhciLegSup = TRUE;
            List[Found].EhciLegSup = Value;
            List[Found].EhciLegSupOffset = (UINT8)ExtendCap;

            Value = 0;
            if (!EFI_ERROR (PciIo->Pci.Read (PciIo, EfiPciIoWidthUint32, ExtendCap + 4, 1, &Value))) {
              List[Found].EhciLegCtl = Value;
            }
          }
        }
      }
    } else if (List[Found].ProgInterface == 0x00) {
      //
      // UHCI: USB_LEGKEY is the 16-bit register at PCI 0xC0.  Most ICH
      // parts implement it; a part that does not reads 0xFFFF.
      //
      Value16 = 0;
      if (!EFI_ERROR (PciIo->Pci.Read (PciIo, EfiPciIoWidthUint16, 0xC0, 1, &Value16)) &&
          (Value16 != 0xFFFF))
      {
        List[Found].HasUhciLegKey = TRUE;
        List[Found].UhciLegKey = Value16;
      }
    }

    Found++;
  }

  FreePool (Handles);
  return Found;
}

/**
  Claim the USB controllers for the native stack.

  Installs the policy protocol, runs the DXE dispatcher (which is what lets the
  depex-gated UHCI/EHCI/bus/keyboard/mass-storage drivers load), and connects
  every USB host controller so driver binding runs.  Two passes are used: the
  first starts the host controllers, the second lets the bus and mass-storage
  drivers bind to what the first created.

  @param  ControllerCount  Receives the number of controllers found.

  @retval EFI_NOT_FOUND          there is no USB host controller.
  @retval EFI_SUCCESS            the policy was installed and the controllers
                                 were connected; whether a volume appeared is
                                 the caller's measurement.
  @retval EFI_*                  the protocol could not be installed.
**/
EFI_STATUS
Sse42HvUsbNativeClaim (
  OUT UINTN  *ControllerCount
  )
{
  EFI_STATUS           Status;
  EFI_HANDLE           *Handles;
  UINTN                Count;
  UINTN                Index;
  UINTN                UsbCount;
  UINTN                Pass;
  EFI_HANDLE           UsbHandles[SSE42HV_USB_MAX_CONTROLLERS];
  EFI_PCI_IO_PROTOCOL  *PciIo;
  PCI_TYPE00           Pci;
  EFI_HANDLE           PolicyHandle;
  EFI_DXE_SERVICES     *DxeServices;
  STATIC UINT8         PolicyMarker;

  if (ControllerCount != NULL) {
    *ControllerCount = 0;
  }

  Handles  = NULL;
  Count    = 0;
  UsbCount = 0;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiPciIoProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  for (Index = 0; (Index < Count) && (UsbCount < SSE42HV_USB_MAX_CONTROLLERS); Index++) {
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiPciIoProtocolGuid, (VOID **)&PciIo))) {
      continue;
    }

    if (EFI_ERROR (PciIo->Pci.Read (PciIo, EfiPciIoWidthUint32, 0, sizeof (Pci) / sizeof (UINT32), &Pci))) {
      continue;
    }

    if ((Pci.Hdr.ClassCode[2] == PCI_CLASS_SERIAL) &&
        (Pci.Hdr.ClassCode[1] == PCI_CLASS_SERIAL_USB) &&
        UsbProgInterfaceSupported (Pci.Hdr.ClassCode[0]))
    {
      UsbHandles[UsbCount++] = Handles[Index];
    }
  }

  FreePool (Handles);

  if (UsbCount == 0) {
    return EFI_NOT_FOUND;
  }

  if (ControllerCount != NULL) {
    *ControllerCount = UsbCount;
  }

  //
  // Installing the protocol is what makes the depex-gated native drivers
  // dispatchable.  The marker pointer only has to be non-NULL; the presence of
  // the protocol is the whole contract.
  //
  PolicyHandle = NULL;
  Status = gBS->InstallProtocolInterface (
                  &PolicyHandle,
                  &mUsbNativePolicyGuid,
                  EFI_NATIVE_INTERFACE,
                  &PolicyMarker
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  DxeServices = NULL;
  Status = gBS->LocateProtocol (&gEfiDxeServicesTableGuid, NULL, (VOID **)&DxeServices);
  if (!EFI_ERROR (Status) && (DxeServices != NULL) && (DxeServices->Dispatch != NULL)) {
    DxeServices->Dispatch ();
  } else {
    //
    // Without the DXE Services table the drivers cannot be dispatched; the
    // caller reports that no volume appeared and tells the operator to reboot.
    //
    DEBUG ((DEBUG_ERROR, "Sse42HvUsbNativeClaim: DXE Services unavailable (%r)\n", Status));
  }

  for (Pass = 0; Pass < 2; Pass++) {
    for (Index = 0; Index < UsbCount; Index++) {
      gBS->ConnectController (UsbHandles[Index], NULL, NULL, TRUE);
    }
  }

  return EFI_SUCCESS;
}

/**
  Snapshot the EFI_BLOCK_IO handles before the native claim.
**/
UINTN
Sse42HvUsbSnapshotBlockIo (
  OUT EFI_HANDLE  *List,
  IN  UINTN       Max
  )
{
  EFI_HANDLE  *Handles;
  UINTN       Count;
  UINTN       Index;
  UINTN       Found;

  if ((List == NULL) || (Max == 0)) {
    return 0;
  }

  Handles = NULL;
  Count   = 0;
  Found   = 0;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles))) {
    return 0;
  }

  for (Index = 0; (Index < Count) && (Found < Max); Index++) {
    List[Found++] = Handles[Index];
  }

  FreePool (Handles);
  return Found;
}

/**
  Count block handles that are not in the snapshot (published after it).
**/
UINTN
Sse42HvUsbCountNewBlockIo (
  IN CONST EFI_HANDLE  *Before,
  IN UINTN             BeforeCount
  )
{
  EFI_HANDLE  *Handles;
  UINTN       Count;
  UINTN       Index;
  UINTN       Other;
  UINTN       New;
  BOOLEAN     Seen;

  Handles = NULL;
  Count   = 0;
  New     = 0;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles))) {
    return 0;
  }

  for (Index = 0; Index < Count; Index++) {
    Seen = FALSE;
    for (Other = 0; Other < BeforeCount; Other++) {
      if (Handles[Index] == Before[Other]) {
        Seen = TRUE;
        break;
      }
    }

    if (!Seen) {
      New++;
    }
  }

  FreePool (Handles);
  return New;
}
