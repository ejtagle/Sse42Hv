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
#include <Protocol/UsbIo.h>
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
  Number of handles that publish Protocol, or 0 when none does.
**/
STATIC
UINTN
UsbCountProtocolHandles (
  IN EFI_GUID  *Protocol
  )
{
  EFI_HANDLE  *Handles;
  UINTN       Count;

  Handles = NULL;
  Count   = 0;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, Protocol, NULL, &Count, &Handles))) {
    return 0;
  }

  if (Handles != NULL) {
    FreePool (Handles);
  }

  return Count;
}

/**
  Number of handles in the whole handle database.
**/
STATIC
UINTN
UsbCountAllHandles (
  VOID
  )
{
  EFI_HANDLE  *Handles;
  UINTN       Count;

  Handles = NULL;
  Count   = 0;
  if (EFI_ERROR (gBS->LocateHandleBuffer (AllHandles, NULL, NULL, &Count, &Handles))) {
    return 0;
  }

  if (Handles != NULL) {
    FreePool (Handles);
  }

  return Count;
}

/**
  Offer every handle that currently publishes Protocol to the driver bindings.

  ConnectController() returns EFI_ALREADY_STARTED for an already-bound handle
  and EFI_NOT_FOUND for one no driver claims; both are the normal answer for
  most of the database and are not failures.  Anything else is counted and the
  first one is returned, but the walk continues: one bad handle must not hide
  the device the loop is looking for.
**/
STATIC
EFI_STATUS
UsbConnectProtocolHandles (
  IN  EFI_GUID  *Protocol,   // NULL: every handle in the database
  OUT UINTN     *Connected,
  OUT UINTN     *Failed
  )
{
  EFI_HANDLE  *Handles;
  UINTN       Count;
  UINTN       Index;
  EFI_STATUS  Status;
  EFI_STATUS  FirstFailure;

  Handles      = NULL;
  Count        = 0;
  FirstFailure = EFI_SUCCESS;
  *Connected   = 0;
  *Failed      = 0;

  if (EFI_ERROR (gBS->LocateHandleBuffer (
                       (Protocol == NULL) ? AllHandles : ByProtocol,
                       Protocol,
                       NULL,
                       &Count,
                       &Handles
                       )))
  {
    return EFI_SUCCESS;
  }

  for (Index = 0; Index < Count; Index++) {
    Status = gBS->ConnectController (Handles[Index], NULL, NULL, TRUE);
    if (!EFI_ERROR (Status)) {
      (*Connected)++;
    } else if ((Status == EFI_ALREADY_STARTED) || (Status == EFI_NOT_FOUND)) {
      //
      // Already bound, or no driver claims it: the normal answer.
      //
    } else {
      if (FirstFailure == EFI_SUCCESS) {
        FirstFailure = Status;
      }

      (*Failed)++;
    }
  }

  if (Handles != NULL) {
    FreePool (Handles);
  }

  return FirstFailure;
}

/**
  Connect until the handle database stops growing.

  This is the missing half of the native claim.  ConnectController() on a USB
  host controller creates the controller's UsbIo children *during* the call,
  and the DXE boot-services ConnectController() only offers handles that exist
  when it is called: the children are therefore never offered to
  UsbMassStorageDxe by a single walk (this is exactly why
  BdsLibConnectAllEfi()'s one-shot snapshot cannot bind native USB at boot).
  The same is true one level up: the mass-storage bind publishes BlockIo on the
  UsbIo handle, PartitionDxe publishes the partition children, and FatDxe binds
  those - each layer exists only after the previous connect call.

  So: walk the UsbIo handles, then the whole database, and repeat until a whole
  pass adds no handle at all.  The loop is bounded and the bound is a named
  failure (EFI_TIMEOUT) with the pass/handle counts in the report, so a driver
  that keeps producing handles is reported instead of spinning the menu.

  @param  Report  Receives the outcome and the measured handle counts.

  @retval EFI_SUCCESS   the database stopped growing.
  @retval EFI_TIMEOUT   SSE42HV_USB_CONNECT_MAX_PASSES was reached; the
                        report carries the counts of the last pass.
**/
EFI_STATUS
Sse42HvUsbConnectUntilStable (
  OUT SSE42HV_USB_CONNECT_REPORT  *Report
  )
{
  UINTN       Pass;
  UINTN       PreviousTotal;
  UINTN       PreviousUsbIo;
  UINTN       CurrentTotal;
  UINTN       CurrentUsbIo;
  UINTN       Connected;
  UINTN       Failed;

  ZeroMem (Report, sizeof (*Report));
  Report->Status = EFI_SUCCESS;

  PreviousTotal = UsbCountAllHandles ();
  PreviousUsbIo = UsbCountProtocolHandles (&gEfiUsbIoProtocolGuid);

  for (Pass = 0; Pass < SSE42HV_USB_CONNECT_MAX_PASSES; Pass++) {
    //
    // 1. The interfaces the host-controller bind created: this is what offers
    //    the mass-storage driver the UsbIo it never saw.
    //
    UsbConnectProtocolHandles (&gEfiUsbIoProtocolGuid, &Connected, &Failed);

    //
    // 2. Everything else: the BlockIo the mass-storage bind just published,
    //    then the partition children, then the SimpleFileSystem on them.
    //
    UsbConnectProtocolHandles (NULL, &Connected, &Failed);

    CurrentTotal = UsbCountAllHandles ();
    CurrentUsbIo = UsbCountProtocolHandles (&gEfiUsbIoProtocolGuid);

    Report->Passes         = Pass + 1;
    Report->UsbIoHandles   = CurrentUsbIo;
    Report->BlockIoHandles = UsbCountProtocolHandles (&gEfiBlockIoProtocolGuid);

    if ((CurrentTotal == PreviousTotal) && (CurrentUsbIo == PreviousUsbIo)) {
      Report->Stable = TRUE;
      Report->Status = EFI_SUCCESS;
      return EFI_SUCCESS;
    }

    PreviousTotal = CurrentTotal;
    PreviousUsbIo = CurrentUsbIo;
  }

  Report->Stable = FALSE;
  Report->Status = EFI_TIMEOUT;
  DEBUG ((
    DEBUG_ERROR,
    "Sse42HvUsbConnectUntilStable: bound hit after %d passes (UsbIo=%d BlockIo=%d)\n",
    (UINT32)Report->Passes,
    (UINT32)Report->UsbIoHandles,
    (UINT32)Report->BlockIoHandles
    ));
  return EFI_TIMEOUT;
}

/**
  Claim the USB controllers for the native stack.

  Installs the policy protocol, runs the DXE dispatcher (which is what lets the
  depex-gated UHCI/EHCI/bus/keyboard/mass-storage drivers load), connects every
  USB host controller so driver binding runs, and then runs the bounded
  connect-until-stable loop.  Two host-controller passes are used: the first
  starts the host controllers, the second lets the bus driver bind; the loop
  afterwards is what lets the mass-storage, partition and file-system drivers
  see the handles those calls created.

  @param  ControllerCount  Receives the number of controllers found.
  @param  ConnectReport    Receives the connect-until-stable outcome.

  @retval EFI_NOT_FOUND          there is no USB host controller.
  @retval EFI_SUCCESS            the policy was installed and the controllers
                                 were connected; whether a volume appeared is
                                 the caller's measurement.
  @retval EFI_*                  the protocol could not be installed.
**/
EFI_STATUS
Sse42HvUsbNativeClaim (
  OUT UINTN                        *ControllerCount,
  OUT SSE42HV_USB_CONNECT_REPORT    *ConnectReport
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
  if (ConnectReport != NULL) {
    ZeroMem (ConnectReport, sizeof (*ConnectReport));
    ConnectReport->Status = EFI_NOT_FOUND;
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

  //
  // The DXE Services table is a *system configuration table*, not a protocol:
  // DxeMain publishes it with CoreInstallConfigurationTable() (see
  // MdeModulePkg/Core/Dxe/DxeMain/DxeMain.c).  LocateProtocol() on
  // gEfiDxeServicesTableGuid therefore always returns EFI_NOT_FOUND here, and
  // the first version of this function silently skipped Dispatch() - which made
  // the whole one-way door a no-op: the policy was installed, but the
  // depex-gated drivers were never dispatched, so the connects below found no
  // driver binding and no USB volume could appear.  Measured in Bochs on
  // 2026-12-09: ConnectController() returned EFI_NOT_FOUND for both host
  // controllers and the USB2_HC handle count stayed 0.
  //
  DxeServices = NULL;
  if (gST->ConfigurationTable != NULL) {
    for (Index = 0; Index < gST->NumberOfTableEntries; Index++) {
      if (CompareGuid (&gST->ConfigurationTable[Index].VendorGuid, &gEfiDxeServicesTableGuid)) {
        DxeServices = (EFI_DXE_SERVICES *) gST->ConfigurationTable[Index].VendorTable;
        break;
      }
    }
  }

  if ((DxeServices != NULL) && (DxeServices->Dispatch != NULL)) {
    //
    // Dispatch() is what turns the installed policy protocol into dispatched
    // driver bindings.  It is called from an application context (this menu),
    // which is legal: the dispatcher is not running and ready-to-boot has not
    // been signalled, so the scheduled queue still holds the gated drivers.
    //
    Status = DxeServices->Dispatch ();
  } else {
    //
    // Without the DXE Services table the drivers cannot be dispatched; the
    // caller reports that no volume appeared and tells the operator to reboot.
    //
    Status = EFI_NOT_FOUND;
    DEBUG ((DEBUG_ERROR, "Sse42HvUsbNativeClaim: DXE Services table not found\n"));
  }

  for (Pass = 0; Pass < 2; Pass++) {
    for (Index = 0; Index < UsbCount; Index++) {
      gBS->ConnectController (UsbHandles[Index], NULL, NULL, TRUE);
    }
  }

  //
  // The host-controller connects above created the UsbIo children after the
  // handle database was walked, so a one-shot connect-all can never bind them.
  // Connect until the database stops growing; a bound hit is reported, not
  // hidden.
  //
  if (ConnectReport != NULL) {
    Sse42HvUsbConnectUntilStable (ConnectReport);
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
