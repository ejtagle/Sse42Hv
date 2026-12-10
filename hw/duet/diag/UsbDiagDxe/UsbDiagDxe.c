/** @file
  UsbDiagDxe - DUET USB enumeration diagnostic (DIAGNOSTIC BUILD ONLY).

  The question this driver answers, on a machine where the firmware
  enumerated no volume at all:

    "With the native USB stack in the firmware volume, no volumes were
     enumerated at all."

  That sentence is compatible with five very different worlds, and each one
  has a different fix:

    1. NO PCI USB CONTROLLER was found by the PCI bus driver.
       -> the firmware does not see the chipset's USB at all (PCI root
          bridge, class code, or the controller is hidden/disabled).

    2. A controller exists but NO HOST-CONTROLLER DRIVER BOUND it
       (no EFI_USB2_HC_PROTOCOL on the handle).
       -> the driver is not in the FV, was not dispatched, its Supported()
          refused the device, or DriverBindingStart() failed (controller
          reset / legacy-support handshake / MMIO).

    3. The driver bound (EFI_USB2_HC_PROTOCOL present) but NO ROOT-HUB PORT
       reports a connection.
       -> controller initialisation or port routing (EHCI port owner /
          companion handoff) - the device is invisible to both controllers.

    4. A port is connected, but UsbBus produced NO UsbIo handle.
       -> enumeration (port reset, descriptor read, SetAddress, SetConfig)
          failed after the port reported the device.

    5. UsbIo exists, but there is NO SimpleFileSystem volume.
       -> UsbMassStorage/BlockIo/Partition/FAT failed on a device the USB
          bus did see (mass-storage Start refused, BOT reset, media not
          ready, no partition table, unreadable FAT).

  The driver paints the whole answer, including the evidence for all five,
  straight into the 80x25 VGA text buffer at 0xB8000 (no console protocol:
  it runs at TPL_CALLBACK where ConOut is not safe, and on this platform the
  text buffer is the surface an operator can photograph).  It also mirrors
  the same report to COM1 (polled, bounded) so a serial capture can assert
  on it where one exists.

  It samples every 500 ms for 25 s (so a slow enumeration is visible as a
  "first seen at" time rather than as an empty report), paints each second,
  then paints the final screen, cancels its timer and stops the CPU.  The
  firmware stops on the diagnostic screen, which is the point: nothing else
  may repaint over the evidence.

  NOT part of the shipped firmware volume.  hw/duet/build_usb_diag.ps1 adds
  it to a diagnostic-only FV variant.

  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>

#include <Guid/GlobalVariable.h>
#include <IndustryStandard/Acpi10.h>
#include <IndustryStandard/Pci.h>
#include <IndustryStandard/Usb.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/DiskIo.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/PciIo.h>
#include <Protocol/PciRootBridgeIo.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/SimpleTextInEx.h>
#include <Protocol/SimplePointer.h>
#include <Protocol/Usb2HostController.h>
#include <Protocol/UsbIo.h>

#include "UsbDiagFont.h"

//
// Set to 1 by the A/B experiment build only.  It writes a one-entry
// BootOrder variable before BDS runs, so the pre-0006 BDS ("connect all
// only when BootOrder is absent") takes its skip path.  It must stay 0 in
// the image handed to an operator: it is a *test fixture*, not a fix.
//
#ifndef USB_DIAG_SEED_BOOTORDER
#define USB_DIAG_SEED_BOOTORDER  0
#endif

//
// Set to 1 by the A/B experiment build only.  On every sample it clears the
// EHCI USBLEGSUP / UHCI emulation register of a controller that no UEFI
// driver has bound yet, erasing whatever the BIOS/SeaBIOS left there, so the
// screen shows only what the UEFI driver's legacy handoff does.
// It must stay 0 in the image handed to an operator: clearing the state would
// hide the very BIOS ownership the operator is photographing.
//
#ifndef USB_DIAG_CLEAR_LEGACY
#define USB_DIAG_CLEAR_LEGACY  0
#endif

#define DIAG_COLS            80
#define DIAG_ROWS            25
#define DIAG_MAX_CTRL        6
#define DIAG_MAX_PORTS       10
#define DIAG_MAX_BLK         8
#define DIAG_MAX_SFS         6
#define DIAG_MAX_USB         4
#define DIAG_PATH_CHARS      64
//
// The PCI half of the report.  Two independent views:
//
//   * mPciIo[]   - every EFI_PCI_IO_PROTOCOL the bus driver published, with
//                  the BAR attributes GetBarAttributes() reports.  This is the
//                  NVMe-BAR0 diagnostic: a controller with a BAR base of 0
//                  shows up here as "bar0=M:00000000/0".
//   * mRawPci[]  - what the bus itself answers, read through the root
//                  bridge's Pci.Read, whether or not a PciIo exists.  A
//                  device that answers here but has no PciIo is present but
//                  unbound by the bus driver; a device that answers 0xFFFF is
//                  absent from the bus as the firmware sees it.
//
#define DIAG_MAX_PCI_IO      20
#define DIAG_MAX_RAW_PCI     40
#define DIAG_MAX_RB          2
#define DIAG_RAW_BUS_SPAN    4             // buses scanned raw, from MinBus
#define DIAG_PCI_BARS        6

#define DIAG_SAMPLE_US       500000        // 500 ms, in 100 ns units
#define DIAG_FREEZE_TICKS    50            // 50 * 500 ms = 25 s
#define DIAG_TEXT_ATTR       0x07
#define DIAG_HEAD_ATTR       0x0F

#define DIAG_INT13_DP_GUID \
  { 0x6f2a9c14, 0x3b7d, 0x4e58, { 0x9a, 0x61, 0x2c, 0x84, 0x7f, 0x05, 0xd3, 0x11 } }

typedef struct {
  BOOLEAN                Present;
  UINTN                  Segment;
  UINTN                  Bus;
  UINTN                  Device;
  UINTN                  Function;
  UINT16                 VendorId;
  UINT16                 DeviceId;
  UINT8                  ProgIf;
  UINT64                 Bar0;
  UINT8                  BarIsIo;
  UINT32                 Legacy;
  BOOLEAN                LegacyValid;
  BOOLEAN                Bound;
  UINT8                  MaxSpeed;
  UINT8                  PortCount;
  UINT8                  Is64Bit;
  UINT8                  ConnectedPorts;
  UINT8                  EnabledPorts;
  EFI_STATUS             CapStatus;
  EFI_USB_PORT_STATUS    Port[DIAG_MAX_PORTS];
  EFI_STATUS             PortStatus[DIAG_MAX_PORTS];
} DIAG_CTRL;

typedef struct {
  BOOLEAN                Present;
  BOOLEAN                Partition;
  BOOLEAN                ReadOnly;
  BOOLEAN                Mounted;
  UINT64                 LastBlock;
  UINT32                 BlockSize;
  CHAR8                  Path[DIAG_PATH_CHARS];
} DIAG_BLK;

typedef struct {
  BOOLEAN                Present;
  CHAR8                  Path[DIAG_PATH_CHARS];
} DIAG_SFS;

typedef struct {
  BOOLEAN                Present;
  UINT16                 VendorId;
  UINT16                 ProductId;
  UINT8                  Class;
  UINT8                  SubClass;
  UINT8                  Protocol;
  CHAR8                  Path[DIAG_PATH_CHARS];
} DIAG_USB;

//
// One PciIo handle: the bus driver's own view.  Bar[] holds what
// GetBarAttributes() reports, which is the *decoded* resource, not the raw
// config dword: Type 0xFF means the attribute call failed, 0 means I/O and
// 1 means memory (EFI_ACPI_ADDRESS_SPACE_TYPE_IO / _MEM).
//
typedef struct {
  UINTN      Segment;
  UINTN      Bus;
  UINTN      Device;
  UINTN      Function;
  UINT16     VendorId;
  UINT16     DeviceId;
  UINT8      Class;
  UINT8      SubClass;
  UINT8      ProgIf;
  BOOLEAN    BarValid[DIAG_PCI_BARS];
  UINT8      BarType[DIAG_PCI_BARS];
  UINT64     BarBase[DIAG_PCI_BARS];
  UINT64     BarLen[DIAG_PCI_BARS];
} DIAG_PCI_IO;

//
// One raw config-space function as the root bridge answers it.  Never
// interpreted: VendorId 0xFFFF means the firmware's own config cycle said
// "no function here".
//
typedef struct {
  UINT8      Bus;
  UINT8      Device;
  UINT8      Function;
  UINT16     VendorId;
  UINT16     DeviceId;
  UINT8      Class;
  UINT8      SubClass;
  UINT8      ProgIf;
  UINT8      HeaderType;
  UINT32     Bar[DIAG_PCI_BARS];
  BOOLEAN    HasPciIo;
} DIAG_RAW_PCI;

//
// One root bridge's published apertures, from Configuration().  This is the
// EFI_ACPI_ADDRESS_SPACE_DESCRIPTOR list the bus driver reads; a device BAR
// that falls outside all of it cannot be served by this root bridge.
//
typedef struct {
  BOOLEAN    Present;
  UINT16     MinBus;
  UINT16     MaxBus;
  BOOLEAN    HasIo;
  UINT64     IoBase;
  UINT64     IoLimit;
  BOOLEAN    HasMem32;
  UINT64     Mem32Base;
  UINT64     Mem32Limit;
  BOOLEAN    HasMem64;
  UINT64     Mem64Base;
  UINT64     Mem64Limit;
} DIAG_RB;

STATIC CHAR8       mScreen[DIAG_ROWS][DIAG_COLS + 1];
STATIC UINT8       mAttr[DIAG_ROWS];
STATIC DIAG_CTRL   mCtrl[DIAG_MAX_CTRL];
STATIC UINTN       mCtrlCount;
STATIC DIAG_BLK    mBlk[DIAG_MAX_BLK];
STATIC UINTN       mBlkCount;
STATIC DIAG_SFS    mSfs[DIAG_MAX_SFS];
STATIC UINTN       mSfsCount;
STATIC UINTN       mUsbIoCount;
STATIC UINTN       mDiskIoCount;
STATIC UINTN       mTextInCount;
STATIC UINTN       mPointerCount;
STATIC UINTN       mUsbDevCount;
STATIC DIAG_USB    mUsb[DIAG_MAX_USB];
STATIC UINTN       mBlockHandles;
STATIC UINTN       mPartHandles;
STATIC UINTN       mBoundCount;
STATIC UINTN       mConnectedPorts;
STATIC UINTN       mMsIfaces;
STATIC UINTN       mMsBotIfaces;
STATIC UINT8       mMsOtherProto;
STATIC UINTN       mTicks;
STATIC UINTN       mFirstUsbIo;
STATIC UINTN       mFirstBlk;
STATIC UINTN       mFirstSfs;
STATIC UINTN       mFirstPciIo;
STATIC UINTN       mFirst1d;
STATIC UINTN       mPciIoTotal;
STATIC DIAG_PCI_IO mPciIo[DIAG_MAX_PCI_IO];
STATIC UINTN       mPciIoCount;
STATIC DIAG_RAW_PCI mRawPci[DIAG_MAX_RAW_PCI];
STATIC UINTN       mRawPciCount;
STATIC UINTN       mRawBus0Count;
STATIC UINTN       mRaw1dMask;
STATIC DIAG_RB     mRb[DIAG_MAX_RB];
STATIC UINTN       mRbCount;
STATIC EFI_EVENT   mTimer;
STATIC BOOLEAN     mFrozen;
STATIC EFI_STATUS  mSeedStatus;

STATIC CONST EFI_GUID  mInt13Guid = DIAG_INT13_DP_GUID;

//
// ---------------------------------------------------------------- serial ---
//
// A polled COM1 that can never hang: every wait for the transmitter is
// bounded, and a machine with no UART simply drops the bytes.
//
#define DIAG_COM1  0x3F8

STATIC
VOID
DiagSerialInit (
  VOID
  )
{
  IoWrite8 (DIAG_COM1 + 1, 0x00);   // no UART interrupts
  IoWrite8 (DIAG_COM1 + 3, 0x80);   // DLAB on
  IoWrite8 (DIAG_COM1 + 0, 0x01);   // divisor 1 = 115200
  IoWrite8 (DIAG_COM1 + 1, 0x00);
  IoWrite8 (DIAG_COM1 + 3, 0x03);   // 8N1, DLAB off
  IoWrite8 (DIAG_COM1 + 2, 0x07);   // FIFO on, cleared
  IoWrite8 (DIAG_COM1 + 4, 0x03);   // DTR + RTS
}

STATIC
VOID
DiagSerialChar (
  IN CHAR8  C
  )
{
  UINTN  Spin;

  for (Spin = 0; Spin < 100000; Spin++) {
    if ((IoRead8 (DIAG_COM1 + 5) & 0x20) != 0) {
      break;
    }
  }
  IoWrite8 (DIAG_COM1, (UINT8) C);
}

STATIC
VOID
DiagSerialStr (
  IN CONST CHAR8  *Text
  )
{
  while (*Text != '\0') {
    if (*Text == '\n') {
      DiagSerialChar ('\r');
    }
    DiagSerialChar (*Text++);
  }
}

//
// ------------------------------------------------- GOP graphics surface ----
//
// 0xB8000 is only the display while the VGA is in a text mode.  BDS can leave
// it: `PlatformBdsPolicyBehavior()` -> `PlatformBdsEnterFrontPage()` calls
// `BdsSetConsoleMode(TRUE)`, which finds the ConSplitter's *virtual* GOP on
// gST->ConsoleOutHandle and sets the setup mode (PcdSetupVideo* = 800x600) on
// the physical VBE GOP.  From that moment the front page and this driver both
// write 0xB8000, and nothing scans it out: the report is still produced (COM1
// carries every sample) but the screen is blank.  Measured in Bochs with a PCI
// VGA adapter (`pci: ..., slot1=pcivga`), the same topology as the board's
// IGD: the VBE 800x600x32 mode is set at t=1.4 s and the 0xB8000 dump is blank
// while COM1 reaches FINAL at t=25 s.
//
// Paint the same 80x25 rows on the active GOP surface too.  The text path is
// kept as-is, so a machine whose BDS never switches (or whose firmware has no
// GOP) still shows the report on the VGA text buffer.  The last paint before
// the freeze is the one that matters: BDS is suspended in the timer callback,
// so it cannot switch the mode again afterwards.
//
STATIC EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *mGfxRow;
STATIC UINTN                          mGfxRowPixels;

//
// Standard VGA text-mode palette, Blue/Green/Red order for
// EFI_GRAPHICS_OUTPUT_BLT_PIXEL.  Only attributes 0x07 (normal) and 0x0F
// (header) are used by this report, but the table is the whole 16 entries so a
// future row style cannot silently paint black-on-black.
//
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  mGfxPalette[16] = {
  { 0x00, 0x00, 0x00, 0x00 },   // 0 black
  { 0xAA, 0x00, 0x00, 0x00 },   // 1 blue
  { 0x00, 0xAA, 0x00, 0x00 },   // 2 green
  { 0xAA, 0xAA, 0x00, 0x00 },   // 3 cyan
  { 0x00, 0x00, 0xAA, 0x00 },   // 4 red
  { 0xAA, 0x00, 0xAA, 0x00 },   // 5 magenta
  { 0x00, 0x55, 0xAA, 0x00 },   // 6 brown
  { 0xAA, 0xAA, 0xAA, 0x00 },   // 7 light grey
  { 0x55, 0x55, 0x55, 0x00 },   // 8 dark grey
  { 0xFF, 0x55, 0x55, 0x00 },   // 9 bright blue
  { 0x55, 0xFF, 0x55, 0x00 },   // 10 bright green
  { 0xFF, 0xFF, 0x55, 0x00 },   // 11 bright cyan
  { 0x55, 0x55, 0xFF, 0x00 },   // 12 bright red
  { 0xFF, 0x55, 0xFF, 0x00 },   // 13 bright magenta
  { 0x55, 0xFF, 0xFF, 0x00 },   // 14 yellow
  { 0xFF, 0xFF, 0xFF, 0x00 }    // 15 white
};

/**
  The active GOP.

  The ConOut handle is asked first: it is the surface BDS itself drives (the
  ConSplitter installs a virtual GOP there and forwards its Blt to the physical
  adapter), so it is the one whose SetMode made the text buffer invisible.  The
  protocol database is the fallback for an earlier phase where ConSplitter has
  not started yet.
**/
STATIC
EFI_GRAPHICS_OUTPUT_PROTOCOL *
DiagGfxFind (
  VOID
  )
{
  EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop;

  Gop = NULL;
  if ((gST->ConsoleOutHandle != NULL) &&
      !EFI_ERROR (gBS->HandleProtocol (
                    gST->ConsoleOutHandle,
                    &gEfiGraphicsOutputProtocolGuid,
                    (VOID **) &Gop
                    )) &&
      (Gop != NULL) && (Gop->Mode != NULL) && (Gop->Mode->Info != NULL))
  {
    return Gop;
  }

  Gop = NULL;
  if (!EFI_ERROR (gBS->LocateProtocol (
                    &gEfiGraphicsOutputProtocolGuid,
                    NULL,
                    (VOID **) &Gop
                    )) &&
      (Gop != NULL) && (Gop->Mode != NULL) && (Gop->Mode->Info != NULL))
  {
    return Gop;
  }

  return NULL;
}

STATIC
VOID
DiagGfxPaint (
  VOID
  )
{
  EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop;
  UINTN                         Width;
  UINTN                         Height;
  UINTN                         CellW;
  UINTN                         CellH;
  UINTN                         Scale;
  UINTN                         XOff;
  UINTN                         YOff;
  UINTN                         Row;
  UINTN                         Col;
  UINTN                         Gx;
  UINTN                         Gy;
  UINTN                         Sx;
  UINTN                         Sy;
  UINTN                         Pixel;
  UINTN                         Pixels;
  UINT8                         Attr;
  UINT8                         Fg;
  UINT8                         Bg;
  UINT8                         Ch;
  UINT8                         Bits;
  CONST UINT8                   *Glyph;

  Gop = DiagGfxFind ();
  if (Gop == NULL) {
    // No GOP anywhere: the machine is on the VGA text buffer, as before.
    return;
  }

  Width  = Gop->Mode->Info->HorizontalResolution;
  Height = Gop->Mode->Info->VerticalResolution;
  CellW  = Width / DIAG_COLS;
  CellH  = Height / DIAG_ROWS;

  //
  // A mode smaller than the native 8x16 cell cannot carry the 80x25 report
  // legibly; the text buffer is still painted, and this is not the board's
  // 800x600 mode.  Refusing here is better than clipping rows off-screen.
  //
  if ((CellW < USB_DIAG_FONT_WIDTH) || (CellH < USB_DIAG_FONT_HEIGHT)) {
    return;
  }

  //
  // Integer scale: 1x on 640x480/800x600/1024x768, 2x on 1280x1024 and larger.
  // The glyph is centred in its cell so the 80 columns line up with the
  // text-mode layout even though the pixel cell is wider than 8.
  //
  Scale = CellW / USB_DIAG_FONT_WIDTH;
  if ((CellH / USB_DIAG_FONT_HEIGHT) < Scale) {
    Scale = CellH / USB_DIAG_FONT_HEIGHT;
  }
  if (Scale < 1) {
    Scale = 1;
  }
  if (Scale > 2) {
    Scale = 2;
  }
  XOff = (CellW - USB_DIAG_FONT_WIDTH * Scale) / 2;
  YOff = (CellH - USB_DIAG_FONT_HEIGHT * Scale) / 2;

  Pixels = Width * CellH;
  if (Pixels > mGfxRowPixels) {
    if (mGfxRow != NULL) {
      gBS->FreePool (mGfxRow);
      mGfxRow = NULL;
      mGfxRowPixels = 0;
    }
    if (EFI_ERROR (gBS->AllocatePool (
                      EfiBootServicesData,
                      Pixels * sizeof (EFI_GRAPHICS_OUTPUT_BLT_PIXEL),
                      (VOID **) &mGfxRow
                      )))
    {
      mGfxRow = NULL;
      return;
    }
    mGfxRowPixels = Pixels;
  }
  if (mGfxRow == NULL) {
    return;
  }

  for (Row = 0; Row < DIAG_ROWS; Row++) {
    Attr = mAttr[Row];
    Bg   = (UINT8) ((Attr >> 4) & 0x0F);
    Fg   = (UINT8) (Attr & 0x0F);

    for (Pixel = 0; Pixel < Pixels; Pixel++) {
      mGfxRow[Pixel] = mGfxPalette[Bg];
    }

    for (Col = 0; Col < DIAG_COLS; Col++) {
      Ch = (UINT8) mScreen[Row][Col];
      if ((Ch < USB_DIAG_FONT_FIRST_CHAR) || (Ch > USB_DIAG_FONT_LAST_CHAR)) {
        Ch = ' ';
      }
      Glyph = mUsbDiagFont8x16[Ch - USB_DIAG_FONT_FIRST_CHAR];
      for (Gy = 0; Gy < USB_DIAG_FONT_HEIGHT; Gy++) {
        Bits = Glyph[Gy];
        if (Bits == 0) {
          continue;
        }
        for (Gx = 0; Gx < USB_DIAG_FONT_WIDTH; Gx++) {
          if ((Bits & (UINT8) (0x80u >> Gx)) == 0) {
            continue;
          }
          for (Sy = 0; Sy < Scale; Sy++) {
            for (Sx = 0; Sx < Scale; Sx++) {
              UINTN  Px;
              UINTN  Py;

              Px = Col * CellW + XOff + Gx * Scale + Sx;
              Py = Gy * Scale + YOff + Sy;
              if ((Px < Width) && (Py < CellH)) {
                mGfxRow[Py * Width + Px] = mGfxPalette[Fg];
              }
            }
          }
        }
      }
    }

    //
    // One Blt per text row: the source is one row of cells, so the buffer is
    // Width * CellH pixels at worst, and a slow adapter Blt is paid 25 times
    // once per painted second (and once per frozen page) - never per glyph.
    //
    Gop->Blt (
           Gop,
           mGfxRow,
           EfiBltBufferToVideo,
           0,
           0,
           0,
           Row * CellH,
           Width,
           CellH,
           Width * sizeof (EFI_GRAPHICS_OUTPUT_BLT_PIXEL)
           );
  }
}

//
// ------------------------------------------------------------- VGA text ----
//
STATIC
VOID
DiagFlush (
  VOID
  )
{
  volatile UINT16  *Vga;
  UINTN            Row;
  UINTN            Col;
  UINT8            Attr;
  CHAR8            Ch;

  Vga = (volatile UINT16 *) (UINTN) 0xB8000;
  for (Row = 0; Row < DIAG_ROWS; Row++) {
    Attr = mAttr[Row];
    for (Col = 0; Col < DIAG_COLS; Col++) {
      Ch = mScreen[Row][Col];
      if (Ch == '\0') {
        Ch = ' ';
      }
      Vga[Row * DIAG_COLS + Col] = (UINT16) (((UINT16) Attr << 8) | (UINT8) Ch);
    }
  }

  //
  // The same rows on the GOP surface, when one is up.  Text mode and a VBE
  // mode both end up carrying the report; whichever the firmware scans out is
  // the one the operator photographs.
  //
  DiagGfxPaint ();
}

STATIC
VOID
DiagClear (
  VOID
  )
{
  UINTN  Row;

  for (Row = 0; Row < DIAG_ROWS; Row++) {
    SetMem (mScreen[Row], DIAG_COLS, ' ');
    mScreen[Row][DIAG_COLS] = '\0';
    mAttr[Row]              = DIAG_TEXT_ATTR;
  }
}

#define ROW(_r, ...) \
  AsciiSPrint ((CHAR8 *) mScreen[(_r)], DIAG_COLS + 1, __VA_ARGS__)

//
// ------------------------------------------------------- device path ------
//
#define DP_TYPE(_n)     (((EFI_DEVICE_PATH_PROTOCOL *) (_n))->Type)
#define DP_SUBTYPE(_n)  (((EFI_DEVICE_PATH_PROTOCOL *) (_n))->SubType)
#define DP_LEN(_n)      (ReadUnaligned16 ((CONST UINT16 *) &((EFI_DEVICE_PATH_PROTOCOL *) (_n))->Length) & 0x3FFF)

STATIC
BOOLEAN
DiagDpIsEnd (
  IN EFI_DEVICE_PATH_PROTOCOL  *Node
  )
{
  return (BOOLEAN) ((DP_TYPE (Node) == END_DEVICE_PATH_TYPE) &&
                    (DP_SUBTYPE (Node) == END_ENTIRE_DEVICE_PATH_SUBTYPE));
}

STATIC
EFI_DEVICE_PATH_PROTOCOL *
DiagDpNext (
  IN EFI_DEVICE_PATH_PROTOCOL  *Node
  )
{
  return (EFI_DEVICE_PATH_PROTOCOL *) ((UINT8 *) Node + DP_LEN (Node));
}

// A deliberately small device-path printer: the nodes that name a block or
// filesystem device on this platform (PCI, USB, HD, the INT13 vendor node)
// plus a raw type/subtype for anything else.  It does not use the
// DevicePathToText protocol, so it works before that driver is dispatched.
//
STATIC
VOID
DiagAppend (
  IN OUT CHAR8  *Out,
  IN UINTN      Size,
  IN CONST CHAR8 *Text
  )
{
  UINTN  Len;
  UINTN  Index;

  Len = AsciiStrLen (Out);
  if (Len + 1 >= Size) {
    return;
  }
  for (Index = 0; (Text[Index] != '\0') && (Len + 1 < Size); Index++) {
    Out[Len++] = Text[Index];
  }
  Out[Len] = '\0';
}

STATIC
VOID
DiagPathText (
  IN  EFI_DEVICE_PATH_PROTOCOL  *Path,
  OUT CHAR8                     *Out,
  IN  UINTN                     Size
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *Node;
  CHAR8                     Piece[24];
  UINTN                     Guard;

  Out[0] = '\0';
  if (Path == NULL) {
    DiagAppend (Out, Size, "(none)");
    return;
  }

  Node  = Path;
  Guard = 0;
  while (!DiagDpIsEnd (Node) && (Guard++ < 16)) {
    switch (DP_TYPE (Node)) {
    case HARDWARE_DEVICE_PATH:
      if (DP_SUBTYPE (Node) == HW_PCI_DP) {
        PCI_DEVICE_PATH  *Pci;

        Pci = (PCI_DEVICE_PATH *) Node;
        AsciiSPrint (Piece, sizeof (Piece), "Pci(%x,%x)", Pci->Device, Pci->Function);
        DiagAppend (Out, Size, Piece);
      } else if (DP_SUBTYPE (Node) == HW_VENDOR_DP) {
        VENDOR_DEVICE_PATH  *Ven;

        Ven = (VENDOR_DEVICE_PATH *) Node;
        if (CompareGuid (&Ven->Guid, &mInt13Guid) &&
            (DP_LEN (Node) >= sizeof (VENDOR_DEVICE_PATH) + 1))
        {
          UINT8  *Drive;

          Drive = (UINT8 *) ((UINT8 *) Ven + sizeof (VENDOR_DEVICE_PATH));
          AsciiSPrint (Piece, sizeof (Piece), "Int13(%02x)", *Drive);
          DiagAppend (Out, Size, Piece);
        } else {
          DiagAppend (Out, Size, "HwVen");
        }
      } else {
        AsciiSPrint (Piece, sizeof (Piece), "Hw%x", DP_SUBTYPE (Node));
        DiagAppend (Out, Size, Piece);
      }
      break;

    case MESSAGING_DEVICE_PATH:
      if (DP_SUBTYPE (Node) == MSG_USB_DP) {
        USB_DEVICE_PATH  *Usb;

        Usb = (USB_DEVICE_PATH *) Node;
        AsciiSPrint (Piece, sizeof (Piece), "USB(%x,%x)", Usb->ParentPortNumber, Usb->InterfaceNumber);
        DiagAppend (Out, Size, Piece);
      } else if (DP_SUBTYPE (Node) == MSG_USB_CLASS_DP) {
        DiagAppend (Out, Size, "UsbCls");
      } else if (DP_SUBTYPE (Node) == MSG_SCSI_DP) {
        SCSI_DEVICE_PATH  *Scsi;

        Scsi = (SCSI_DEVICE_PATH *) Node;
        AsciiSPrint (Piece, sizeof (Piece), "Scsi(%x,%x)", Scsi->Pun, Scsi->Lun);
        DiagAppend (Out, Size, Piece);
      } else if (DP_SUBTYPE (Node) == MSG_SATA_DP) {
        DiagAppend (Out, Size, "Sata");
      } else {
        AsciiSPrint (Piece, sizeof (Piece), "Msg%x", DP_SUBTYPE (Node));
        DiagAppend (Out, Size, Piece);
      }
      break;

    case MEDIA_DEVICE_PATH:
      if (DP_SUBTYPE (Node) == MEDIA_HARDDRIVE_DP) {
        HARDDRIVE_DEVICE_PATH  *Hd;

        Hd = (HARDDRIVE_DEVICE_PATH *) Node;
        AsciiSPrint (Piece, sizeof (Piece), "HD(%x)", (UINT32) Hd->PartitionNumber);
        DiagAppend (Out, Size, Piece);
      } else {
        AsciiSPrint (Piece, sizeof (Piece), "Med%x", DP_SUBTYPE (Node));
        DiagAppend (Out, Size, Piece);
      }
      break;

    default:
      AsciiSPrint (Piece, sizeof (Piece), "%x.%x", DP_TYPE (Node), DP_SUBTYPE (Node));
      DiagAppend (Out, Size, Piece);
      break;
    }

    DiagAppend (Out, Size, "/");
    Node = DiagDpNext (Node);
  }

  if (Out[0] == '\0') {
    DiagAppend (Out, Size, "(empty)");
  }
}

STATIC
CHAR8 *
DiagHandlePath (
  IN EFI_HANDLE  Handle,
  OUT CHAR8      *Out,
  IN UINTN       Size
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *Path;

  Path = NULL;
  if (EFI_ERROR (gBS->HandleProtocol (Handle, &gEfiDevicePathProtocolGuid, (VOID **) &Path))) {
    Path = NULL;
  }
  DiagPathText (Path, Out, Size);
  return Out;
}

//
// -------------------------------------------------------------- sampling ---
//
#if USB_DIAG_CLEAR_LEGACY
STATIC
VOID
DiagClearCtrlLegacy (
  IN EFI_PCI_IO_PROTOCOL  *PciIo,
  IN UINT8                ProgIf
  );
#endif
STATIC
UINTN
DiagCountHandles (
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
  FreePool (Handles);
  return Count;
}

STATIC
VOID
DiagSampleController (
  IN OUT DIAG_CTRL            *Ctrl,
  IN     EFI_PCI_IO_PROTOCOL  *PciIo,
  IN     EFI_HANDLE            Handle
  )
{
  UINT32                          Header[3];
  EFI_USB2_HC_PROTOCOL            *Usb2Hc;
  EFI_STATUS                      Status;
  UINT8                           Index;
  UINT64                          Supports;
  UINT32                          LegacyOffset;
  EFI_ACPI_ADDRESS_SPACE_DESCRIPTOR *Bar;

  Ctrl->Present = TRUE;

  PciIo->GetLocation (
           PciIo,
           &Ctrl->Segment,
           &Ctrl->Bus,
           &Ctrl->Device,
           &Ctrl->Function
           );

  ZeroMem (Header, sizeof (Header));
  if (EFI_ERROR (PciIo->Pci.Read (PciIo, EfiPciIoWidthUint32, 0, 3, Header))) {
    return;
  }
  Ctrl->VendorId = (UINT16) (Header[0] & 0xFFFF);
  Ctrl->DeviceId = (UINT16) (Header[0] >> 16);
  Ctrl->ProgIf   = (UINT8) ((Header[2] >> 8) & 0xFF);

#if USB_DIAG_CLEAR_LEGACY
  //
  // A/B fixture: while no host-controller driver owns this controller, erase
  // the BIOS's legacy state so the sample below shows only the UEFI handoff.
  //
  Usb2Hc = NULL;
  if (EFI_ERROR (gBS->HandleProtocol (Handle, &gEfiUsb2HcProtocolGuid, (VOID **) &Usb2Hc))) {
    DiagClearCtrlLegacy (PciIo, Ctrl->ProgIf);
  }
#endif

  //
  // The legacy-USB handoff state.  EhciDxe's EhcClearLegacySupport() writes
  // the OS-owned semaphore (bit 24) in the EHCI USBLEGSUP register at the
  // extended-capability offset (0x68 on this platform); UhciDxe's
  // UhciTurnOffUsbEmulation() writes zero to the UHCI USB emulation register
  // at 0xC0.  Both are compiled in only when PcdTurnOffUsbLegacySupport is
  // TRUE, which is exactly the point of this line: on a board it shows
  // whether the firmware took the controller from the BIOS/SMM, and in a
  // before/after build it shows the flag's effect.
  //
  Ctrl->Legacy      = 0;
  Ctrl->LegacyValid = FALSE;
  if ((Ctrl->ProgIf == 0x20) || (Ctrl->ProgIf == 0x00)) {
    LegacyOffset = (Ctrl->ProgIf == 0x20) ? 0x68 : 0xC0;
    if (!EFI_ERROR (PciIo->Pci.Read (PciIo, EfiPciIoWidthUint32, LegacyOffset, 1, &Ctrl->Legacy))) {
      Ctrl->LegacyValid = TRUE;
    }
  }

  //
  // BAR0: remember the base and whether it is I/O or memory.  An unassigned
  // BAR prints as 0 and is itself a finding (PCI bus driver did not program
  // it, so a MMIO-mapped controller cannot be touched).
  //
  Supports = 0;
  Bar      = NULL;
  Ctrl->Bar0     = 0;
  Ctrl->BarIsIo  = 0xFF;
  if (!EFI_ERROR (PciIo->GetBarAttributes (PciIo, 0, &Supports, (VOID **) &Bar)) && (Bar != NULL)) {
    Ctrl->Bar0    = Bar->AddrRangeMin;
    Ctrl->BarIsIo = (UINT8) Bar->ResType;
    FreePool (Bar);
  }

  //
  // The host-controller driver publishes EFI_USB2_HC_PROTOCOL on the
  // controller handle inside DriverBindingStart().  Its presence is
  // therefore the exact answer to "did a driver bind this controller", and
  // its root-hub accessors are the firmware's own view of the ports.
  //
  Usb2Hc = NULL;
  Status = gBS->HandleProtocol (Handle, &gEfiUsb2HcProtocolGuid, (VOID **) &Usb2Hc);
  if (EFI_ERROR (Status) || (Usb2Hc == NULL)) {
    Ctrl->Bound = FALSE;
    return;
  }

  Ctrl->Bound = TRUE;

  Ctrl->CapStatus = Usb2Hc->GetCapability (
                              Usb2Hc,
                              &Ctrl->MaxSpeed,
                              &Ctrl->PortCount,
                              &Ctrl->Is64Bit
                              );
  if (EFI_ERROR (Ctrl->CapStatus)) {
    return;
  }
  if (Ctrl->PortCount > DIAG_MAX_PORTS) {
    Ctrl->PortCount = DIAG_MAX_PORTS;
  }

  for (Index = 0; Index < Ctrl->PortCount; Index++) {
    ZeroMem (&Ctrl->Port[Index], sizeof (Ctrl->Port[Index]));
    Ctrl->PortStatus[Index] = Usb2Hc->GetRootHubPortStatus (
                                        Usb2Hc,
                                        Index + 1,
                                        &Ctrl->Port[Index]
                                        );
    if (EFI_ERROR (Ctrl->PortStatus[Index])) {
      continue;
    }
    if ((Ctrl->Port[Index].PortStatus & USB_PORT_STAT_CONNECTION) != 0) {
      Ctrl->ConnectedPorts++;
      mConnectedPorts++;
    }
    if ((Ctrl->Port[Index].PortStatus & USB_PORT_STAT_ENABLE) != 0) {
      Ctrl->EnabledPorts++;
    }
  }
}

// ---------------------------------------------------------------- PCI -----
//
// The USB question and the NVMe BAR0 question share one instrument: what the
// bus driver published (PciIo + GetBarAttributes) next to what the hardware
// answers (raw config cycles through the root bridge).  A device that answers
// raw but has no PciIo is present-and-unbound; one that answers 0xFFFF is
// absent from the firmware's bus.
//
STATIC
VOID
DiagPciReadHandle (
  OUT DIAG_PCI_IO            *Io,
  IN  EFI_PCI_IO_PROTOCOL    *PciIo
  )
{
  UINT32                             Header[3];
  UINTN                              Bar;
  UINT64                             Supports;
  EFI_ACPI_ADDRESS_SPACE_DESCRIPTOR  *Desc;

  ZeroMem (Io, sizeof (*Io));

  if (EFI_ERROR (PciIo->GetLocation (PciIo, &Io->Segment, &Io->Bus, &Io->Device, &Io->Function))) {
    return;
  }

  ZeroMem (Header, sizeof (Header));
  if (!EFI_ERROR (PciIo->Pci.Read (PciIo, EfiPciIoWidthUint32, 0, 3, Header))) {
    Io->VendorId = (UINT16) (Header[0] & 0xFFFF);
    Io->DeviceId = (UINT16) (Header[0] >> 16);
    Io->Class    = (UINT8) ((Header[2] >> 24) & 0xFF);
    Io->SubClass = (UINT8) ((Header[2] >> 16) & 0xFF);
    Io->ProgIf   = (UINT8) ((Header[2] >> 8) & 0xFF);
  }

  for (Bar = 0; Bar < DIAG_PCI_BARS; Bar++) {
    Supports = 0;
    Desc     = NULL;
    if (EFI_ERROR (PciIo->GetBarAttributes (PciIo, (UINT8) Bar, &Supports, (VOID **) &Desc)) ||
        (Desc == NULL)) {
      continue;
    }
    Io->BarValid[Bar] = TRUE;
    Io->BarType[Bar]  = (UINT8) Desc->ResType;
    Io->BarBase[Bar]  = Desc->AddrRangeMin;
    Io->BarLen[Bar]   = Desc->AddrLen;
    FreePool (Desc);
  }
}

STATIC
VOID
DiagPciScan (
  VOID
  )
{
  EFI_HANDLE                         *Handles;
  UINTN                              Count;
  UINTN                              Index;
  EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL    *Rb;
  EFI_PCI_IO_PROTOCOL                *PciIo;
  EFI_ACPI_ADDRESS_SPACE_DESCRIPTOR  *Desc;
  DIAG_RAW_PCI                       *Raw;
  DIAG_RB                            *RbInfo;
  UINT8                              Header[0x40];
  UINT16                             Vendor;
  UINT64                             Address;
  UINTN                              Bus;
  UINTN                              Device;
  UINTN                              Function;
  UINTN                              FirstBus;
  UINTN                              BusSpan;
  UINTN                              Bar;

  mPciIoTotal   = 0;
  mPciIoCount   = 0;
  mRawPciCount  = 0;
  mRawBus0Count = 0;
  mRaw1dMask    = 0;
  mRbCount      = 0;
  ZeroMem (mPciIo, sizeof (mPciIo));
  ZeroMem (mRawPci, sizeof (mRawPci));
  ZeroMem (mRb, sizeof (mRb));

  //
  // 1. Every PciIo handle: the bus driver's view, with BAR attributes.
  //
  Handles = NULL;
  Count   = 0;
  if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiPciIoProtocolGuid, NULL, &Count, &Handles))) {
    mPciIoTotal = Count;
    for (Index = 0; (Index < Count) && (mPciIoCount < DIAG_MAX_PCI_IO); Index++) {
      PciIo = NULL;
      if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiPciIoProtocolGuid, (VOID **) &PciIo)) ||
          (PciIo == NULL)) {
        continue;
      }
      DiagPciReadHandle (&mPciIo[mPciIoCount], PciIo);
      mPciIoCount++;
    }
    FreePool (Handles);
  }
  if ((mPciIoTotal != 0) && (mFirstPciIo == 0)) {
    mFirstPciIo = mTicks;
  }

  //
  // 2. The root bridge's own view: published apertures and raw config space.
  //
  Handles = NULL;
  Count   = 0;
  if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiPciRootBridgeIoProtocolGuid, NULL, &Count, &Handles))) {
    for (Index = 0; (Index < Count) && (mRbCount < DIAG_MAX_RB); Index++) {
      Rb = NULL;
      if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiPciRootBridgeIoProtocolGuid, (VOID **) &Rb)) ||
          (Rb == NULL)) {
        continue;
      }
      RbInfo = &mRb[mRbCount];
      ZeroMem (RbInfo, sizeof (*RbInfo));
      RbInfo->Present = TRUE;

      Desc = NULL;
      if (!EFI_ERROR (Rb->Configuration (Rb, (VOID **) &Desc)) && (Desc != NULL)) {
        while (Desc->Desc != ACPI_END_TAG_DESCRIPTOR) {
          switch (Desc->ResType) {
          case ACPI_ADDRESS_SPACE_TYPE_BUS:
            RbInfo->MinBus = (UINT16) Desc->AddrRangeMin;
            RbInfo->MaxBus = (UINT16) Desc->AddrRangeMax;
            break;
          case ACPI_ADDRESS_SPACE_TYPE_IO:
            RbInfo->HasIo   = TRUE;
            RbInfo->IoBase  = Desc->AddrRangeMin;
            RbInfo->IoLimit = Desc->AddrRangeMax;
            break;
          case ACPI_ADDRESS_SPACE_TYPE_MEM:
            if (Desc->AddrSpaceGranularity == 64) {
              RbInfo->HasMem64   = TRUE;
              RbInfo->Mem64Base  = Desc->AddrRangeMin;
              RbInfo->Mem64Limit = Desc->AddrRangeMax;
            } else {
              RbInfo->HasMem32   = TRUE;
              RbInfo->Mem32Base  = Desc->AddrRangeMin;
              RbInfo->Mem32Limit = Desc->AddrRangeMax;
            }
            break;
          default:
            break;
          }
          Desc++;
        }
      }

      FirstBus = RbInfo->MinBus;
      BusSpan  = (UINTN) RbInfo->MaxBus - FirstBus + 1;
      if ((RbInfo->MaxBus < FirstBus) || (BusSpan > DIAG_RAW_BUS_SPAN)) {
        BusSpan = DIAG_RAW_BUS_SPAN;
      }

      for (Bus = FirstBus; Bus < FirstBus + BusSpan; Bus++) {
        for (Device = 0; Device <= PCI_MAX_DEVICE; Device++) {
          for (Function = 0; Function <= PCI_MAX_FUNC; Function++) {
            //
            // Deliberately no "function 0 absent => skip the device" here:
            // the whole point is to see a device whose function 0 is hidden
            // while its later functions still answer.
            //
            Address = EFI_PCI_ADDRESS (Bus, Device, Function, 0);
            Vendor  = 0xFFFF;
            if (EFI_ERROR (Rb->Pci.Read (Rb, EfiPciWidthUint16, Address, 1, &Vendor))) {
              continue;
            }
            if (Vendor == 0xFFFF) {
              continue;
            }

            ZeroMem (Header, sizeof (Header));
            if (EFI_ERROR (Rb->Pci.Read (Rb, EfiPciWidthUint8, Address, sizeof (Header), Header))) {
              continue;
            }
            if ((Header[0] == 0xFF) && (Header[1] == 0xFF)) {
              continue;
            }

            if (Bus == FirstBus) {
              mRawBus0Count++;
              if (Device == 0x1D) {
                mRaw1dMask |= LShiftU64 (1, Function);
                if ((mFirst1d == 0) && (Function == 0)) {
                  mFirst1d = (mTicks == 0) ? 1 : mTicks;
                }
              }
            }

            if (mRawPciCount >= DIAG_MAX_RAW_PCI) {
              continue;
            }
            Raw = &mRawPci[mRawPciCount];
            ZeroMem (Raw, sizeof (*Raw));
            Raw->Bus        = (UINT8) Bus;
            Raw->Device     = (UINT8) Device;
            Raw->Function   = (UINT8) Function;
            Raw->VendorId   = (UINT16) (Header[0] | ((UINT16) Header[1] << 8));
            Raw->DeviceId   = (UINT16) (Header[2] | ((UINT16) Header[3] << 8));
            Raw->ProgIf     = Header[0x09];
            Raw->SubClass   = Header[0x0A];
            Raw->Class      = Header[0x0B];
            Raw->HeaderType = Header[0x0E];
            for (Bar = 0; Bar < DIAG_PCI_BARS; Bar++) {
              Raw->Bar[Bar] = (UINT32) Header[0x10 + Bar * 4] |
                               ((UINT32) Header[0x11 + Bar * 4] << 8) |
                               ((UINT32) Header[0x12 + Bar * 4] << 16) |
                               ((UINT32) Header[0x13 + Bar * 4] << 24);
            }
            //
            // Cross-reference with the handle list: this is the line that
            // separates "absent" from "present but the bus driver did not
            // publish an EFI_PCI_IO_PROTOCOL for it".
            //
            for (Index = 0; Index < mPciIoCount; Index++) {
              if ((mPciIo[Index].Bus == Bus) &&
                  (mPciIo[Index].Device == Device) &&
                  (mPciIo[Index].Function == Function)) {
                Raw->HasPciIo = TRUE;
                break;
              }
            }
            mRawPciCount++;
          }
        }
      }
      mRbCount++;
    }
    FreePool (Handles);
  }
}

STATIC
VOID
DiagSample (
  VOID
  )
{
  EFI_HANDLE           *Handles;
  UINTN                Count;
  UINTN                Index;
  EFI_PCI_IO_PROTOCOL  *PciIo;
  UINT32               Header[3];

  mCtrlCount = 0;
  ZeroMem (mCtrl, sizeof (mCtrl));
  mBoundCount     = 0;
  mConnectedPorts = 0;

  Handles = NULL;
  Count   = 0;
  if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiPciIoProtocolGuid, NULL, &Count, &Handles))) {
    for (Index = 0; (Index < Count) && (mCtrlCount < DIAG_MAX_CTRL); Index++) {
      PciIo = NULL;
      if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiPciIoProtocolGuid, (VOID **) &PciIo)) ||
          (PciIo == NULL))
      {
        continue;
      }
      ZeroMem (Header, sizeof (Header));
      if (EFI_ERROR (PciIo->Pci.Read (PciIo, EfiPciIoWidthUint32, 0, 3, Header))) {
        continue;
      }
      //
      // PCI class 0x0C (serial bus), subclass 0x03 (USB): every UHCI, OHCI,
      // EHCI and xHCI controller, regardless of programming interface.
      //
      if (((Header[2] >> 24) & 0xFF) != 0x0C) {
        continue;
      }
      if (((Header[2] >> 16) & 0xFF) != 0x03) {
        continue;
      }
      DiagSampleController (&mCtrl[mCtrlCount], PciIo, Handles[Index]);
      mCtrlCount++;
    }
    FreePool (Handles);
  }

  for (Index = 0; Index < mCtrlCount; Index++) {
    if (mCtrl[Index].Bound) {
      mBoundCount++;
    }
  }

  //
  // Block devices: the media facts and the device path.  A BlockIo whose
  // path continues out of a USB node is a USB-backed disk; one rooted at the
  // INT13 vendor node is the BIOS path.
  //
  mBlkCount      = 0;
  mBlockHandles  = 0;
  mPartHandles   = 0;
  ZeroMem (mBlk, sizeof (mBlk));

  Handles = NULL;
  Count   = 0;
  if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles))) {
    mBlockHandles = Count;
    for (Index = 0; (Index < Count) && (mBlkCount < DIAG_MAX_BLK); Index++) {
      EFI_BLOCK_IO_PROTOCOL  *Bio;

      Bio = NULL;
      if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **) &Bio)) ||
          (Bio == NULL) || (Bio->Media == NULL))
      {
        continue;
      }
      mBlk[mBlkCount].Present   = TRUE;
      mBlk[mBlkCount].Partition = Bio->Media->LogicalPartition ? TRUE : FALSE;
      mBlk[mBlkCount].ReadOnly  = Bio->Media->ReadOnly ? TRUE : FALSE;
      mBlk[mBlkCount].LastBlock = Bio->Media->LastBlock;
      mBlk[mBlkCount].BlockSize = Bio->Media->BlockSize;
      if (Bio->Media->LogicalPartition) {
        mPartHandles++;
      }
      DiagHandlePath (Handles[Index], mBlk[mBlkCount].Path, sizeof (mBlk[mBlkCount].Path));
      mBlkCount++;
    }
    FreePool (Handles);
  }

  //
  // File systems: a volume means PartitionDxe and FatPkg both accepted the
  // block device.  Remember which BlockIo path is mounted, so "BlockIo
  // published but no volume" (world 5) is visible per device.
  //
  mSfsCount = 0;
  ZeroMem (mSfs, sizeof (mSfs));
  Handles = NULL;
  Count   = 0;
  if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles))) {
    for (Index = 0; (Index < Count) && (mSfsCount < DIAG_MAX_SFS); Index++) {
      mSfs[mSfsCount].Present = TRUE;
      DiagHandlePath (Handles[Index], mSfs[mSfsCount].Path, sizeof (mSfs[mSfsCount].Path));
      mSfsCount++;
    }
    FreePool (Handles);
  }

  for (Index = 0; Index < mBlkCount; Index++) {
    UINTN  Sfs;

    for (Sfs = 0; Sfs < mSfsCount; Sfs++) {
      if (AsciiStrCmp (mBlk[Index].Path, mSfs[Sfs].Path) == 0) {
        mBlk[Index].Mounted = TRUE;
      }
    }
  }

  //
  // USB devices the bus produced, with the interface class that decides which
  // device driver can bind them (3/1/1 = HID boot keyboard, 8/6/50 = mass
  // storage BOT).  This is what separates "no driver for this interface" from
  // "the driver's Start() failed".
  //
  mUsbDevCount = 0;
  mMsIfaces    = 0;
  mMsBotIfaces = 0;
  mMsOtherProto = 0;
  ZeroMem (mUsb, sizeof (mUsb));
  Handles = NULL;
  Count   = 0;
  if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiUsbIoProtocolGuid, NULL, &Count, &Handles))) {
    mUsbIoCount = Count;
    for (Index = 0; (Index < Count) && (mUsbDevCount < DIAG_MAX_USB); Index++) {
      EFI_USB_IO_PROTOCOL       *UsbIo;
      EFI_USB_INTERFACE_DESCRIPTOR  IfDesc;
      EFI_USB_DEVICE_DESCRIPTOR     DevDesc;

      UsbIo = NULL;
      if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiUsbIoProtocolGuid, (VOID **) &UsbIo)) ||
          (UsbIo == NULL))
      {
        continue;
      }
      ZeroMem (&IfDesc, sizeof (IfDesc));
      ZeroMem (&DevDesc, sizeof (DevDesc));
      mUsb[mUsbDevCount].Present = TRUE;
      if (!EFI_ERROR (UsbIo->UsbGetInterfaceDescriptor (UsbIo, &IfDesc))) {
        mUsb[mUsbDevCount].Class    = IfDesc.InterfaceClass;
        mUsb[mUsbDevCount].SubClass = IfDesc.InterfaceSubClass;
        mUsb[mUsbDevCount].Protocol = IfDesc.InterfaceProtocol;
      }
      if (!EFI_ERROR (UsbIo->UsbGetDeviceDescriptor (UsbIo, &DevDesc))) {
        mUsb[mUsbDevCount].VendorId  = DevDesc.IdVendor;
        mUsb[mUsbDevCount].ProductId = DevDesc.IdProduct;
      }
      DiagHandlePath (Handles[Index], mUsb[mUsbDevCount].Path, sizeof (mUsb[mUsbDevCount].Path));
      //
      // Mass-storage interfaces decide whether UsbMassStorageDxe can bind at
      // all: it accepts only interface class 8 / subclass 6 / protocol 0x50
      // (Bulk-Only Transport).  0x62 is UAS and is never bound (the 201808
      // driver has no UAS transport), so no volume can appear - a protocol
      // mismatch, not a timing race.
      //
      if ((mUsb[mUsbDevCount].Class == 8) && (mUsb[mUsbDevCount].SubClass == 6)) {
        mMsIfaces++;
        if (mUsb[mUsbDevCount].Protocol == 0x50) {
          mMsBotIfaces++;
        } else if (mMsOtherProto == 0) {
          mMsOtherProto = mUsb[mUsbDevCount].Protocol;
        }
      }
      mUsbDevCount++;
    }
    FreePool (Handles);
  } else {
    mUsbIoCount = 0;
  }

  mDiskIoCount  = DiagCountHandles (&gEfiDiskIoProtocolGuid);
  mTextInCount  = DiagCountHandles (&gEfiSimpleTextInputExProtocolGuid);
  mPointerCount = DiagCountHandles (&gEfiSimplePointerProtocolGuid);

  //
  // The PCI half: the bus driver's handles and the hardware's own answers.
  // Sampled after the USB list so a PciIo that appeared during this tick is
  // not counted twice.
  //
  DiagPciScan ();

  if ((mUsbIoCount != 0) && (mFirstUsbIo == 0)) {
    mFirstUsbIo = mTicks;
  }
  if ((mBlkCount != 0) && (mFirstBlk == 0)) {
    mFirstBlk = mTicks;
  }
  if ((mSfsCount != 0) && (mFirstSfs == 0)) {
    mFirstSfs = mTicks;
  }
}

//
// -------------------------------------------------------------- painting ---
//
STATIC
CONST CHAR8 *
DiagSpeedName (
  IN UINT8  MaxSpeed
  )
{
  switch (MaxSpeed) {
  case EFI_USB_SPEED_LOW:
    return "low";
  case EFI_USB_SPEED_FULL:
    return "full";
  case EFI_USB_SPEED_HIGH:
    return "high";
  case EFI_USB_SPEED_SUPER:
    return "super";
  default:
    return "?";
  }
}

STATIC
CONST CHAR8 *
DiagProgIfName (
  IN UINT8  ProgIf
  )
{
  switch (ProgIf) {
  case 0x00:
    return "UHCI";
  case 0x10:
    return "OHCI";
  case 0x20:
    return "EHCI";
  case 0x30:
    return "xHCI";
  case 0x80:
    return "other";
  default:
    return "?";
  }
}

STATIC
CONST CHAR8 *
DiagTickSeconds (
  IN  UINTN  Tick,
  OUT CHAR8  *Buffer,
  IN  UINTN  Size
  )
{
  if (Tick == 0) {
    return "never";
  }
  AsciiSPrint (Buffer, Size, "%d.%01ds", (UINT32) (Tick / 2), (UINT32) ((Tick % 2) * 5));
  return Buffer;
}

STATIC
CHAR8
DiagBarKind (
  IN UINT8  ResType
  )
{
  if (ResType == ACPI_ADDRESS_SPACE_TYPE_IO) {
    return 'I';
  }
  if (ResType == ACPI_ADDRESS_SPACE_TYPE_MEM) {
    return 'M';
  }
  return '?';
}

//
// Find the raw-config entry for one bus:device.function, or NULL.
//
STATIC
DIAG_RAW_PCI *
DiagRawFind (
  IN UINTN  Bus,
  IN UINTN  Device,
  IN UINTN  Function
  )
{
  UINTN  Index;

  for (Index = 0; Index < mRawPciCount; Index++) {
    if ((mRawPci[Index].Bus == Bus) &&
        (mRawPci[Index].Device == Device) &&
        (mRawPci[Index].Function == Function)) {
      return &mRawPci[Index];
    }
  }
  return NULL;
}

STATIC
VOID
DiagPaint (
  IN BOOLEAN  Final
  )
{
  UINTN  Row;
  UINTN  Index;
  UINTN  Port;
  CHAR8  Buf[DIAG_COLS + 1];
  CHAR8  Buf2[32];
  CHAR8  Buf3[32];
  UINTN  Used;

  DiagClear ();

  mAttr[0] = DIAG_HEAD_ATTR;
  ROW (
    0,
    "SSE42HV USB DIAG v2  DUET FV  t=%d.%01ds samples=%d%a",
    (UINT32) (mTicks / 2),
    (UINT32) ((mTicks % 2) * 5),
    (UINT32) mTicks,
    Final ? "  FINAL" : ""
    );

  ROW (
    1,
    "CTRL=%d bound=%d connected-ports=%d | USBIO=%d BLOCKIO=%d(part=%d) SFS=%d DISKIO=%d",
    (UINT32) mCtrlCount,
    (UINT32) mBoundCount,
    (UINT32) mConnectedPorts,
    (UINT32) mUsbIoCount,
    (UINT32) mBlockHandles,
    (UINT32) mPartHandles,
    (UINT32) mSfsCount,
    (UINT32) mDiskIoCount
    );

  Row = 2;
  for (Index = 0; (Index < mCtrlCount) && (Row < DIAG_ROWS - 8); Index++) {
    DIAG_CTRL  *Ctrl;
    CHAR8      Leg[24];
    CONST CHAR8 *Owner;

    Ctrl = &mCtrl[Index];
    //
    // One line per controller, then - only if a port reports a connection -
    // one line with the connected ports.  A board with four UHCI controllers
    // and one EHCI controller must still fit on 25 rows with the handle list.
    //
    Leg[0] = '\0';
    if (Ctrl->LegacyValid) {
      if (Ctrl->ProgIf == 0x20) {
        //
        // EHCI USBLEGSUP: bit 16 = BIOS owned semaphore, bit 24 = OS owned.
        //
        Owner = ((Ctrl->Legacy & 0x01010000) == 0x01000000) ? ":OS" :
                (((Ctrl->Legacy & 0x00010000) != 0) ? ":BIOS" : "");
        AsciiSPrint (Leg, sizeof (Leg), " leg=%08x%a", Ctrl->Legacy, Owner);
      } else {
        AsciiSPrint (Leg, sizeof (Leg), " leg=%04x", Ctrl->Legacy);
      }
    }
    ROW (
      Row,
      "C%d %02x:%02x.%x %a %04x:%04x %a ports=%d conn=%d%a%a",
      (UINT32) Index,
      (UINT32) Ctrl->Bus,
      (UINT32) Ctrl->Device,
      (UINT32) Ctrl->Function,
      DiagProgIfName (Ctrl->ProgIf),
      Ctrl->VendorId,
      Ctrl->DeviceId,
      Ctrl->Bound ? "bound" : "NO-DRIVER",
      (UINT32) Ctrl->PortCount,
      (UINT32) Ctrl->ConnectedPorts,
      (Ctrl->Bound && (Ctrl->PortCount == 0)) ? " cap=0" : "",
      Leg
      );
    Row++;

    if (!Ctrl->Bound || (Ctrl->ConnectedPorts == 0)) {
      continue;
    }

    Used   = 0;
    Buf[0] = '\0';
    for (Port = 0; Port < Ctrl->PortCount; Port++) {
      EFI_USB_PORT_STATUS  *Ps;
      CONST CHAR8          *Spd;

      Ps = &Ctrl->Port[Port];
      if (EFI_ERROR (Ctrl->PortStatus[Port]) ||
          ((Ps->PortStatus & USB_PORT_STAT_CONNECTION) == 0))
      {
        continue;
      }
      Spd = ((Ps->PortStatus & USB_PORT_STAT_HIGH_SPEED) != 0) ? "high" :
            (((Ps->PortStatus & USB_PORT_STAT_LOW_SPEED) != 0) ? "low" : "full");
      AsciiSPrint (
        Buf2,
        sizeof (Buf2),
        "P%d C1 E%d s:%a %s chg:%02x ",
        (UINT32) (Port + 1),
        ((Ps->PortStatus & USB_PORT_STAT_ENABLE) != 0) ? 1 : 0,
        Spd,
        ((Ps->PortStatus & USB_PORT_STAT_OWNER) != 0) ? "OWNER" : "",
        (UINT32) Ps->PortChangeStatus
        );
      AsciiStrCatS (Buf, sizeof (Buf), Buf2);
    }
    if (Buf[0] != '\0') {
      ROW (Row, "    %a", Buf);
      Row++;
    }
  }

  //
  // PCI facts.  This block is the answer to "is the device absent, present
  // but unbound, or present and bound?" and works even when there is no
  // PciIo at all:
  //
  //   * one summary line: how many PciIo handles the bus driver published,
  //     how many root bridges, how many raw devices answered on bus 0, and
  //     when the first PciIo appeared (a late count is a timing finding);
  //   * the 0:1D.0..7 presence mask (P = vendor != 0xFFFF, - = absent) and
  //     how many of them have a PciIo;
  //   * every root bridge's published bus/IO/MMIO apertures - a BAR outside
  //     all of them cannot be served by that root bridge;
  //   * one line per 0:1D function that answered, with its raw class/header
  //     type and its BAR0/BAR4 dwords, plus the 0:1F.2 positive control.
  //
  if (Row < DIAG_ROWS - 6) {
    CHAR8  FnMask[10];
    UINTN  Fn;
    UINTN  Have;
    UINTN  DetailCap;

    Have = 0;
    for (Fn = 0; Fn < 8; Fn++) {
      FnMask[Fn] = ((mRaw1dMask & LShiftU64 (1, Fn)) != 0) ? 'P' : '-';
      if (mRawPciCount != 0) {
        DIAG_RAW_PCI  *R;

        R = DiagRawFind (0, 0x1D, Fn);
        if ((R != NULL) && R->HasPciIo) {
          Have++;
        }
      }
    }
    FnMask[8] = '\0';

    mAttr[Row] = DIAG_HEAD_ATTR;
    ROW (
      Row,
      "PCI pciio=%d/%d rb=%d raw0=%d pciio-first=%a",
      (UINT32) mPciIoTotal,
      (UINT32) mPciIoCount,
      (UINT32) mRbCount,
      (UINT32) mRawBus0Count,
      DiagTickSeconds (mFirstPciIo, Buf2, sizeof (Buf2))
      );
    Row++;

    ROW (
      Row,
      "1d fn0-7=%a  with-pciio=%d  first-raw=%a",
      FnMask,
      (UINT32) Have,
      DiagTickSeconds (mFirst1d, Buf3, sizeof (Buf3))
      );
    Row++;

    for (Index = 0; (Index < mRbCount) && (Row < DIAG_ROWS - 4); Index++) {
      ROW (
        Row,
        "RB%d bus=%02x-%02x IO=%a MEM32=%a",
        (UINT32) Index,
        (UINT32) mRb[Index].MinBus,
        (UINT32) mRb[Index].MaxBus,
        mRb[Index].HasIo ? "present" : "NONE",
        mRb[Index].HasMem32 ? "present" : "NONE"
        );
      Row++;
      if (mRb[Index].HasIo) {
        ROW (Row, "     IO   %04x-%04x", (UINT32) mRb[Index].IoBase, (UINT32) mRb[Index].IoLimit);
        Row++;
      }
      if (mRb[Index].HasMem32) {
        ROW (Row, "     MEM32 %08x-%08x", (UINT32) mRb[Index].Mem32Base, (UINT32) mRb[Index].Mem32Limit);
        Row++;
      }
      if (mRb[Index].HasMem64) {
        ROW (Row, "     MEM64 %08x-%08x", (UINT32) mRb[Index].Mem64Base, (UINT32) mRb[Index].Mem64Limit);
        Row++;
      }
    }

    //
    // With controllers on screen the controller lines are the primary
    // evidence, so the raw detail is capped; with none (the WORLD 1 case)
    // every answering function is printed, which is the whole answer.
    //
    DetailCap = (mCtrlCount == 0) ? 8 : 3;
    for (Fn = 0; (Fn < 8) && (DetailCap != 0) && (Row < DIAG_ROWS - 3); Fn++) {
      DIAG_RAW_PCI  *R;

      R = DiagRawFind (0, 0x1D, Fn);
      if (R == NULL) {
        continue;
      }
      ROW (
        Row,
        "00:1d.%x %04x:%04x cc=%02x%02x%02x ht=%02x b0=%08x b4=%08x PciIo=%a",
        (UINT32) Fn,
        R->VendorId,
        R->DeviceId,
        R->Class,
        R->SubClass,
        R->ProgIf,
        R->HeaderType,
        R->Bar[0],
        R->Bar[4],
        R->HasPciIo ? "Y" : "N"
        );
      Row++;
      DetailCap--;
    }

    if ((mCtrlCount == 0) && (Row < DIAG_ROWS - 2)) {
      DIAG_RAW_PCI  *R;

      R = DiagRawFind (0, 0x1F, 2);
      if (R != NULL) {
        ROW (
          Row,
          "00:1f.2 %04x:%04x cc=%02x%02x%02x ht=%02x b0=%08x b4=%08x PciIo=%a (control)",
          R->VendorId,
          R->DeviceId,
          R->Class,
          R->SubClass,
          R->ProgIf,
          R->HeaderType,
          R->Bar[0],
          R->Bar[4],
          R->HasPciIo ? "Y" : "N"
          );
      } else {
        ROW (Row, "00:1f.2 ABSENT (raw vendor=0xffff) - control for the 1d line");
      }
      Row++;
    }
  }

  if (Row < DIAG_ROWS) {
    ROW (
      Row,
      "FIRST-SEEN usbio=%a blkio=%a sfs=%a",
      DiagTickSeconds (mFirstUsbIo, Buf, sizeof (Buf)),
      DiagTickSeconds (mFirstBlk, Buf2, sizeof (Buf2)),
      DiagTickSeconds (mFirstSfs, Buf3, sizeof (Buf3))
      );
    Row++;
  }

  for (Index = 0; (Index < mBlkCount) && (Row < DIAG_ROWS - 3); Index++) {
    ROW (
      Row,
      "b%d part=%d ro=%d mnt=%d last=%d sz=%d %a",
      (UINT32) Index,
      mBlk[Index].Partition ? 1 : 0,
      mBlk[Index].ReadOnly ? 1 : 0,
      mBlk[Index].Mounted ? 1 : 0,
      (UINT32) mBlk[Index].LastBlock,
      (UINT32) mBlk[Index].BlockSize,
      mBlk[Index].Path
      );
    Row++;
  }

  for (Index = 0; (Index < mUsbDevCount) && (Row < DIAG_ROWS - 4); Index++) {
    ROW (
      Row,
      "u%d cls=%02x/%02x/%02x vid=%04x pid=%04x %a%a",
      (UINT32) Index,
      (UINT32) mUsb[Index].Class,
      (UINT32) mUsb[Index].SubClass,
      (UINT32) mUsb[Index].Protocol,
      mUsb[Index].VendorId,
      mUsb[Index].ProductId,
      mUsb[Index].Path,
      ((mUsb[Index].Class == 8) && (mUsb[Index].SubClass == 6) &&
       (mUsb[Index].Protocol != 0x50)) ? " [NOT-BOT]" : ""
      );
    Row++;
  }

  for (Index = 0; (Index < mSfsCount) && (Row < DIAG_ROWS - 3); Index++) {
    ROW (Row, "s%d %a", (UINT32) Index, mSfs[Index].Path);
    Row++;
  }

  if (Row < DIAG_ROWS - 2) {
    ROW (
      Row,
      "INPUT ConIn-devices=%d pointer=%d (ConSplitter is 1 of them)",
      (UINT32) mTextInCount,
      (UINT32) mPointerCount
      );
    Row++;
  }

  //
  // The verdict: which of the five worlds this screen is in.
  //
  if (Row < DIAG_ROWS - 1) {
    CONST CHAR8  *Verdict;

    if (mCtrlCount == 0) {
      Verdict = "WORLD 1: NO PCI USB CONTROLLER (PCI root bridge / class code / disabled)";
    } else if (mBoundCount == 0) {
      Verdict = "WORLD 2: controller(s) found, NO host-controller driver bound";
    } else if (mConnectedPorts == 0) {
      Verdict = "WORLD 3: driver bound, NO root-hub port reports a connection";
    } else if (mUsbIoCount == 0) {
      Verdict = "WORLD 4: port connected, UsbBus produced NO UsbIo handle";
    } else if (mSfsCount == 0) {
      Verdict = "WORLD 5: UsbIo present, NO SimpleFileSystem volume";
    } else {
      Verdict = "OK: native USB produced a volume";
    }
    mAttr[Row] = DIAG_HEAD_ATTR;
    ROW (Row, "%a", Verdict);
    Row++;

    //
    // The mass-storage verdict the world alone does not give.  It is printed
    // in HEX on purpose: a decimal protocol 80 is 0x50, the BOT interface the
    // driver wants, and reading it as "0x80 (UAS)" sends the investigation
    // down the wrong path.  Two distinct cases:
    //
    //   * every mass-storage interface is non-BOT (UAS is 0x62): the driver
    //     can never bind it, so there is no volume to wait for;
    //   * a BOT 8/6/50 interface is present: the protocol is right, and the
    //     failure is in the driver's Start(), the BOT reset/media state, the
    //     partition table or FAT - not a protocol mismatch.
    //
    if ((mSfsCount == 0) && (Row < DIAG_ROWS - 1)) {
      if ((mMsIfaces != 0) && (mMsBotIfaces == 0)) {
        mAttr[Row] = DIAG_HEAD_ATTR;
        ROW (
          Row,
          "MASS-STORAGE 8/6/%02x (not 0x50/BBB): driver accepts only 0x50",
          (UINT32) mMsOtherProto
          );
        Row++;
        if (Row < DIAG_ROWS - 1) {
          ROW (Row, "=> protocol mismatch: no volume can appear (UAS is 0x62)");
          Row++;
        }
      } else if (mMsBotIfaces != 0) {
        mAttr[Row] = DIAG_HEAD_ATTR;
        ROW (Row, "BOT 8/6/50 PRESENT but NO volume: driver Start/media/FAT failed");
        Row++;
        if (Row < DIAG_ROWS - 1) {
          ROW (Row, "=> not a protocol mismatch; read the BlockIo/UsbMass trace");
          Row++;
        }
      }
    }
  }

  if (Row < DIAG_ROWS) {
    ROW (
      Row,
      "%a  C=conn E=enab s=speed chg=change | %a",
      Final ? "FROZEN - photograph this screen" : "sampling...",
      "b=BlockIo part/ro/mnt s=volume"
      );
    Row++;
  }

  DiagFlush ();
}

//
// Page 2: every EFI_PCI_IO_PROTOCOL the bus driver published, with the BAR
// attributes GetBarAttributes() reports.  This is the NVMe BAR0 diagnostic:
// an NVMe controller the bus driver published shows its BAR0 base and length
// here, and base=0 with length>0 is "the firmware never assigned it".
//
STATIC
VOID
DiagPaintPciHandles (
  IN BOOLEAN  Final
  )
{
  UINTN  Row;
  UINTN  Index;
  UINTN  Bar;
  UINTN  Alt;
  CHAR8  B0[32];
  CHAR8  BAlt[32];
  CHAR8  Kind[2];

  DiagClear ();
  mAttr[0] = DIAG_HEAD_ATTR;

  ROW (
    0,
    "SSE42HV PCI MAP 2/3  PciIo handles=%d listed=%d%a",
    (UINT32) mPciIoTotal,
    (UINT32) mPciIoCount,
    Final ? "  FINAL" : ""
    );
  ROW (1, "BARs from GetBarAttributes: I=io M=mem -=unknown  base/len hex");

  Row = 2;
  for (Index = 0; (Index < mPciIoCount) && (Row < DIAG_ROWS - 1); Index++) {
    DIAG_PCI_IO  *H;

    H = &mPciIo[Index];

    Kind[0] = '?';
    Kind[1] = '\0';
    if (H->BarValid[0]) {
      Kind[0] = DiagBarKind (H->BarType[0]);
      AsciiSPrint (
        B0,
        sizeof (B0),
        "%a:%08x/%x",
        Kind,
        (UINT32) H->BarBase[0],
        (UINT32) H->BarLen[0]
        );
    } else {
      AsciiSPrint (B0, sizeof (B0), "-");
    }

    Alt = 0xFF;
    for (Bar = 1; Bar < DIAG_PCI_BARS; Bar++) {
      if (H->BarValid[Bar] && ((H->BarBase[Bar] != 0) || (H->BarLen[Bar] != 0))) {
        Alt = Bar;
        break;
      }
    }
    if (Alt != 0xFF) {
      Kind[0] = DiagBarKind (H->BarType[Alt]);
      AsciiSPrint (
        BAlt,
        sizeof (BAlt),
        "b%d=%a:%08x/%x",
        (UINT32) Alt,
        Kind,
        (UINT32) H->BarBase[Alt],
        (UINT32) H->BarLen[Alt]
        );
    } else {
      AsciiSPrint (BAlt, sizeof (BAlt), "b?=-");
    }

    ROW (
      Row,
      "%02x:%02x.%x %04x:%04x cc=%02x/%02x/%02x b0=%a %a",
      (UINT32) H->Bus,
      (UINT32) H->Device,
      (UINT32) H->Function,
      H->VendorId,
      H->DeviceId,
      H->Class,
      H->SubClass,
      H->ProgIf,
      B0,
      BAlt
      );
    Row++;
  }

  if (Row < DIAG_ROWS) {
    ROW (Row, "base 0 with len>0 = BAR never assigned; -=no attribute returned");
    Row++;
  }
  if (Row < DIAG_ROWS) {
    ROW (Row, "page 1/3 USB world  2/3 this list  3/3 raw config - cycles 6s");
    Row++;
  }

  DiagFlush ();
}

//
// Page 3: the raw config space of bus 0, straight from the root bridge's
// Pci.Read and independent of any driver.  A device that answers here but has
// no PciIo is "present but the bus driver did not publish it"; a function that
// answers 0xFFFF is absent from the firmware's bus.
//
STATIC
VOID
DiagPaintPciRaw (
  IN BOOLEAN  Final
  )
{
  UINTN  Row;
  UINTN  Index;
  UINTN  Shown;

  DiagClear ();
  mAttr[0] = DIAG_HEAD_ATTR;

  ROW (
    0,
    "SSE42HV PCI MAP 3/3  raw config bus 0  devices=%d%a",
    (UINT32) mRawBus0Count,
    Final ? "  FINAL" : ""
    );
  ROW (1, "raw vendor:device class ht + BAR0..5 dwords; +PciIo = handle exists");

  Row   = 2;
  Shown = 0;
  for (Index = 0; (Index < mRawPciCount) && (Row < DIAG_ROWS - 1); Index++) {
    DIAG_RAW_PCI  *R;

    R = &mRawPci[Index];
    if (R->Bus != 0) {
      continue;
    }
    ROW (
      Row,
      "%02x:%02x.%x %04x:%04x cc=%02x%02x%02x ht=%02x %x %x %x %x %x %x %a",
      (UINT32) R->Bus,
      (UINT32) R->Device,
      (UINT32) R->Function,
      R->VendorId,
      R->DeviceId,
      R->Class,
      R->SubClass,
      R->ProgIf,
      R->HeaderType,
      R->Bar[0],
      R->Bar[1],
      R->Bar[2],
      R->Bar[3],
      R->Bar[4],
      R->Bar[5],
      R->HasPciIo ? "+PciIo" : ""
      );
    Row++;
    Shown++;
  }

  if (Row < DIAG_ROWS) {
    ROW (
      Row,
      "shown %d of %d (COM1 carries the uncapped list; 1d mask=%02x)",
      (UINT32) Shown,
      (UINT32) mRawBus0Count,
      (UINT32) (mRaw1dMask & 0xFF)
      );
    Row++;
  }

  DiagFlush ();
}

STATIC
VOID
DiagSerialPciDump (
  VOID
  )
{
  UINTN  Index;
  UINTN  Bar;
  CHAR8  Line[160];

  DiagSerialStr ("\n--- SSE42HV-PCI-PCIIO ---\n");
  AsciiSPrint (
    Line,
    sizeof (Line),
    "pciio-total=%d listed=%d root-bridges=%d raw-bus0=%d 1d-mask=%02x\n",
    (UINT32) mPciIoTotal,
    (UINT32) mPciIoCount,
    (UINT32) mRbCount,
    (UINT32) mRawBus0Count,
    (UINT32) (mRaw1dMask & 0xFF)
    );
  DiagSerialStr (Line);

  for (Index = 0; Index < mPciIoCount; Index++) {
    AsciiSPrint (
      Line,
      sizeof (Line),
      "io %02x:%02x.%x %04x:%04x cc=%02x/%02x/%02x",
      (UINT32) mPciIo[Index].Bus,
      (UINT32) mPciIo[Index].Device,
      (UINT32) mPciIo[Index].Function,
      mPciIo[Index].VendorId,
      mPciIo[Index].DeviceId,
      mPciIo[Index].Class,
      mPciIo[Index].SubClass,
      mPciIo[Index].ProgIf
      );
    DiagSerialStr (Line);
    for (Bar = 0; Bar < DIAG_PCI_BARS; Bar++) {
      if (!mPciIo[Index].BarValid[Bar]) {
        continue;
      }
      AsciiSPrint (
        Line,
        sizeof (Line),
        " b%d=%c:%08x/%x",
        (UINT32) Bar,
        DiagBarKind (mPciIo[Index].BarType[Bar]),
        (UINT32) mPciIo[Index].BarBase[Bar],
        (UINT32) mPciIo[Index].BarLen[Bar]
        );
      DiagSerialStr (Line);
    }
    DiagSerialStr ("\n");
  }

  DiagSerialStr ("--- SSE42HV-PCI-RAW ---\n");
  for (Index = 0; Index < mRawPciCount; Index++) {
    AsciiSPrint (
      Line,
      sizeof (Line),
      "raw %02x:%02x.%x %04x:%04x cc=%02x%02x%02x ht=%02x b=%x,%x,%x,%x,%x,%x %a\n",
      (UINT32) mRawPci[Index].Bus,
      (UINT32) mRawPci[Index].Device,
      (UINT32) mRawPci[Index].Function,
      mRawPci[Index].VendorId,
      mRawPci[Index].DeviceId,
      mRawPci[Index].Class,
      mRawPci[Index].SubClass,
      mRawPci[Index].ProgIf,
      mRawPci[Index].HeaderType,
      mRawPci[Index].Bar[0],
      mRawPci[Index].Bar[1],
      mRawPci[Index].Bar[2],
      mRawPci[Index].Bar[3],
      mRawPci[Index].Bar[4],
      mRawPci[Index].Bar[5],
      mRawPci[Index].HasPciIo ? "+PciIo" : ""
      );
    DiagSerialStr (Line);
  }
  DiagSerialStr ("--- END SSE42HV-PCI ---\n");
}

STATIC
VOID
DiagSerialDump (
  VOID
  )
{
  UINTN  Row;

  DiagSerialStr ("\n===== SSE42HV-USB-DIAG =====\n");
  for (Row = 0; Row < DIAG_ROWS; Row++) {
    DiagSerialStr (mScreen[Row]);
    DiagSerialStr ("\n");
  }
  DiagSerialStr ("===== END SSE42HV-USB-DIAG =====\n");
}

//
// ------------------------------------------------------- A/B fixture -------
//
#if USB_DIAG_CLEAR_LEGACY
//
// A/B fixture: erase the BIOS's legacy-USB ownership state on a controller
// that no UEFI driver has bound yet.  It is called on every sample while the
// controller is unbound, so the state the BIOS/SeaBIOS left behind is gone by
// the time Ehci/UHCI start; from then on the register shows only what the
// driver's handoff does.  A bound controller is never touched.
//
STATIC
VOID
DiagClearCtrlLegacy (
  IN EFI_PCI_IO_PROTOCOL  *PciIo,
  IN UINT8                ProgIf
  )
{
  UINT32  Zero32;
  UINT16  Zero16;

  Zero32 = 0;
  Zero16 = 0;
  if (ProgIf == 0x20) {
    PciIo->Pci.Write (PciIo, EfiPciIoWidthUint32, 0x68, 1, &Zero32);
  } else if (ProgIf == 0x00) {
    PciIo->Pci.Write (PciIo, EfiPciIoWidthUint16, 0xC0, 1, &Zero16);
  }
}
#endif

//
// ---------------------------------------------------------------- timer ----
//
STATIC
VOID
EFIAPI
DiagTick (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mFrozen) {
    return;
  }

  mTicks++;
  DiagSample ();

  if ((mTicks % 2) == 0) {
    DiagPaint (FALSE);
  }

  if (mTicks >= DIAG_FREEZE_TICKS) {
    mFrozen = TRUE;
    gBS->SetTimer (mTimer, TimerCancel, 0);

    //
    // Three pages, six seconds each, cycling forever.  The CPU never returns
    // to BDS, so nothing else can repaint over the evidence; the cycle is the
    // diag's own, and every page is also dumped to COM1 in full.
    //
    for (;;) {
      DiagPaint (TRUE);
      DiagSerialDump ();
      DiagSerialPciDump ();
      gBS->Stall (6000000);

      DiagPaintPciHandles (TRUE);
      DiagSerialDump ();
      gBS->Stall (6000000);

      DiagPaintPciRaw (TRUE);
      DiagSerialDump ();
      gBS->Stall (6000000);
    }
  }
}

/**
  Entry point: seed the A/B fixture (experiment builds only), arm the
  sampling timer and return, so dispatch and BDS continue normally while the
  report is collected.  The screen is frozen at t=25 s from the timer.
**/
EFI_STATUS
EFIAPI
UsbDiagEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  mTicks      = 0;
  mFirstUsbIo = 0;
  mFirstBlk   = 0;
  mFirstSfs   = 0;
  mFirstPciIo = 0;
  mFirst1d    = 0;
  mFrozen     = FALSE;
  mSeedStatus = EFI_NOT_STARTED;

  DiagSerialInit ();
  DiagClear ();
  ROW (0, "SSE42HV USB DIAG v2  DUET FV  (started, sampling)");
  mAttr[0] = DIAG_HEAD_ATTR;
  DiagFlush ();
  DiagSerialStr ("\nSSE42HV-USB-DIAG: entry, sampling every 500 ms for 25 s\n");

  //
  // A/B fixture: make a BootOrder variable exist before BDS runs, so the
  // pre-0006 BDS ("connect all only when BootOrder is absent") is measured
  // in its skip path.  Compiled out of the operator image.
  //
#if USB_DIAG_SEED_BOOTORDER
  {
    UINT16  Zero;

    Zero = 0;
    mSeedStatus = gRT->SetVariable (
                         L"BootOrder",
                         &gEfiGlobalVariableGuid,
                         EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                         sizeof (Zero),
                         &Zero
                         );
    DiagSerialStr ("SSE42HV-USB-DIAG: seed BootOrder status=");
    DiagSerialChar ((CHAR8) ('0' + ((mSeedStatus == EFI_SUCCESS) ? 1 : 0)));
    DiagSerialStr ("\n");
  }
#endif

  DiagSample ();
  DiagPaint (FALSE);

  Status = gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  DiagTick,
                  NULL,
                  &mTimer
                  );
  if (EFI_ERROR (Status)) {
    DiagSerialStr ("SSE42HV-USB-DIAG: CreateEvent failed\n");
    return EFI_SUCCESS;
  }

  Status = gBS->SetTimer (mTimer, TimerPeriodic, DIAG_SAMPLE_US);
  if (EFI_ERROR (Status)) {
    DiagSerialStr ("SSE42HV-USB-DIAG: SetTimer failed\n");
    return EFI_SUCCESS;
  }

  return EFI_SUCCESS;
}
