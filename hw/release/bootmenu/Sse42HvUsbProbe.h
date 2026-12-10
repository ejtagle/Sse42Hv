/** @file
  USB host-controller probe and native-stack claim interface.

  See Sse42HvUsbProbe.c.  The probe is read-only; the claim is the deliberate
  one-way door the menu's [U] screen opens.

  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef SSE42HV_USB_PROBE_H_
#define SSE42HV_USB_PROBE_H_

#include <Uefi.h>

///
/// The policy protocol the DUET native USB drivers are depex-gated on.  The
/// GUID is declared in DuetPkg/DuetPkg.dec (DuetPkg/Include/Protocol/
/// Sse42HvUsbPolicy.h); this copy is the same value because the menu is built
/// from the Sse42Hv package, not from DuetPkg.  Keep the two in sync.
///
#define SSE42HV_USB_NATIVE_POLICY_PROTOCOL_GUID \
  { 0x5E42A7C1, 0x1B3D, 0x4E8F, { 0x9A, 0x26, 0x7C, 0xD1, 0x44, 0x0B, 0x83, 0x52 } }

#define SSE42HV_USB_MAX_CONTROLLERS  8

///
/// The bounded "connect until stable" loop that follows the native claim.  A
/// host-controller ConnectController() creates its UsbIo children during the
/// call, so a single walk of the handle database can never offer those children
/// to UsbMassStorageDxe.  The loop re-walks the UsbIo handles (and then every
/// handle, for the partition/file-system children the mass-storage bind
/// creates) until a whole pass adds no handle.  The bound exists so a driver
/// that keeps creating handles is reported as a named failure instead of
/// hanging the menu.
///
#define SSE42HV_USB_CONNECT_MAX_PASSES  8

typedef struct {
  BOOLEAN     Stable;           // TRUE: a pass added no handle
  UINTN       Passes;           // passes actually run
  UINTN       UsbIoHandles;     // UsbIo handles at the end
  UINTN       BlockIoHandles;   // BlockIo handles at the end
  EFI_STATUS  Status;           // EFI_SUCCESS or EFI_TIMEOUT (bound hit)
} SSE42HV_USB_CONNECT_REPORT;

typedef struct {
  BOOLEAN  Present;
  UINT16   VendorId;
  UINT16   DeviceId;
  UINT8    ProgInterface;       // 0x00 UHCI, 0x10 OHCI, 0x20 EHCI, 0x30 XHCI
  UINTN    Segment;
  UINTN    Bus;
  UINTN    Device;
  UINTN    Function;
  UINT32   Bar;
  BOOLEAN  HasEhciLegSup;       // EHCI: USBLEGSUP exists at EhciLegSupOffset
  UINT8    EhciLegSupOffset;
  UINT32   EhciLegSup;
  UINT32   EhciLegCtl;          // USBLEGCTLSTS
  BOOLEAN  HasUhciLegKey;
  UINT16   UhciLegKey;
} SSE42HV_USB_CONTROLLER;

UINTN
Sse42HvUsbProbeCollect (
  OUT SSE42HV_USB_CONTROLLER  *List,
  IN  UINTN                   Max
  );

EFI_STATUS
Sse42HvUsbNativeClaim (
  OUT UINTN                        *ControllerCount,
  OUT SSE42HV_USB_CONNECT_REPORT    *ConnectReport
  );

/**
  Snapshot the EFI_BLOCK_IO handles before the native claim, so the caller can
  tell a block device the native stack produced from the INT 13h one that was
  already there.  The INT 13h driver's handles are not removed when the BIOS
  emulation stops; counting all block handles after the claim would hide a
  native failure behind the stale handle.
**/
UINTN
Sse42HvUsbSnapshotBlockIo (
  OUT EFI_HANDLE  *List,
  IN  UINTN       Max
  );

/**
  Count block handles that are not in the snapshot (i.e. published after it).
**/
UINTN
Sse42HvUsbCountNewBlockIo (
  IN CONST EFI_HANDLE  *Before,
  IN UINTN             BeforeCount
  );

#endif
