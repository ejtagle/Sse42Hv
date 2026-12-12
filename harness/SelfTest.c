/** @file
  Sse42Hv test loader: driver + optional Linux kernel, both injected at runtime.

  Nothing here is part of the hypervisor.  The emulator injects one container
  into a buffer we allocate, and this app:

    1. loads the hypervisor driver image from it (LoadImage/StartImage) - the
       same call Clover makes on a file;
    2. if the container also carries a Linux kernel, registers a ReadyToBoot
       callback that boots that kernel through its EFI stub, with the initrd
       published on the LINUX_EFI_INITRD_MEDIA_GUID LoadFile2 protocol.

  Container layout (built by tools/tc_iso_container.py):
      'SSE4' | hv_size | kernel_size | initrd_size | <hv> <kernel> <initrd>

  The kernel is started from a ReadyToBoot callback on purpose: VMX has to be in
  operation first, so the kernel runs as a VMX guest.  StartImage would never
  reach ExitBootServices, where production arms VMX.  (This comment used to say
  PcdSse42HvTestVmxonAtReadyToBoot armed it; no source file ever read that PCD,
  and it was deleted on 2026-12-12.)

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include <Uefi.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/IoLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Protocol/LoadFile2.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/DevicePath.h>
#include <Protocol/GraphicsOutput.h>

#define LOADER_BUFFER_SIZE   (160U * 1024U * 1024U)   // a stripped vmlinux is ~72 MB

#define CONTAINER_MAGIC      0x34455353U     /* "SSE4" */

/*
 * LINUX_EFI_INITRD_MEDIA_GUID - the kernel's EFI stub looks for a LoadFile2
 * instance carrying this vendor device-path node and reads the initrd from it.
 */
#define LINUX_EFI_INITRD_MEDIA_GUID \
  { 0x5568e427, 0x68fc, 0x4f3d, { 0xac, 0x74, 0xca, 0x55, 0x52, 0x31, 0xcc, 0x68 } }

STATIC EFI_GUID  mInitrdMediaGuid = LINUX_EFI_INITRD_MEDIA_GUID;

//
// Kernel command line, passed through either the EFI stub's LoadOptions or the
// boot protocol's cmd_line_ptr.
//
// CI rig command line.  Every option here is load-bearing:
//
//   earlyprintk=serial,ttyS0,115200  CONFIG_EARLY_PRINTK's own early console.
//       It is registered by the `earlyprintk' early_param in
//       arch/x86/kernel/early_printk.c, i.e. from parse_early_param() inside
//       setup_arch(), and it dumps the printk ring that was buffered before it
//       (the `Linux version' banner, `Command line:', e820/memblock output), so
//       a boot that dies inside setup_arch is still readable.
//   earlycon=uart8250,io,0x3f8  the SERIAL_EARLYCON path
//       (CONFIG_SERIAL_EARLYCON).  Two early consoles on purpose: they are
//       registered by different early_params and either one alone can be
//       compiled out of a future fragment.
//   console=tty0 + console=ttyS0  the VGA/fbcon console AND the serial one;
//       the LAST console= wins for /dev/console, so ttyS0 stays last.
//   loglevel=7 ignore_loglevel  keep KERN_INFO on the wire and print even
//       early messages regardless of the level.
//   nokaslr  the loader places the image at a physical address it controls.
//   intremap=off  this rig has no interrupt remapper.
//
// The `acpi_rsdp=0x...' parameter is appended by BootVmlinux/BootBzImage below.
//
STATIC CHAR8  mCmdLine[] =
  "console=tty0 console=ttyS0,115200n8 earlyprintk=serial,ttyS0,115200 "
  "earlycon=uart8250,io,0x3f8 loglevel=7 ignore_loglevel intremap=off nokaslr";

//
// EFI_LOADED_IMAGE_PROTOCOL.LoadOptions is CHAR16* per the UEFI spec, and the
// Linux EFI stub decodes it as UCS-2 (efi_convert_cmdline() reads 16-bit
// characters).  Handing it the CHAR8 command line above makes it consume two
// ASCII bytes per character, so the kernel receives a garbled command line and
// never enables the early console/console it was told about - the observed
// "kernel runs but prints nothing" on the Clover path, where the bzImage has
// to boot through its EFI stub.  Keep a UCS-2 copy for that handoff.
//
STATIC CHAR16  mCmdLineUcs2[sizeof (mCmdLine)];

//
// 64-bit -> 32-bit protected mode transition and jump (BootProtocolAsm.S).
//
VOID
EFIAPI
AsmJumpKernel64 (
  IN UINT32  EntryPoint,
  IN UINT32  BootParams,
  IN UINT32  StackTop
  );

STATIC UINT8  *mKernel      = NULL;
STATIC UINTN   mKernelSize  = 0;
STATIC UINT8  *mInitrd      = NULL;
STATIC UINTN   mInitrdSize  = 0;

//
// Kernel-boot re-entrancy guard.
//
// Two independent events can start the boot: the ReadyToBoot notification and
// the 5 s fallback timer that exists because legacy-BIOS boot managers
// (CloverEFI boot7) never signal ReadyToBoot.  A boot attempt that fails before
// ExitBootServices returns to the caller, so without a guard the fallback would
// start a second one - a second timer chain, a second LoadImage, duplicated
// kernel/initrd allocations and a duplicated log.  The first entrant owns the
// boot and cancels the fallback so it cannot fire behind the attempt either.
//
STATIC BOOLEAN    mKernelBootStarted  = FALSE;
STATIC EFI_EVENT  mKernelBootFallback = NULL;

STATIC
VOID
SerialInit (
  VOID
  )
{
  IoWrite8 (0x3F9, 0x00);
  IoWrite8 (0x3FB, 0x80);
  IoWrite8 (0x3F8, 0x01);
  IoWrite8 (0x3F9, 0x00);
  IoWrite8 (0x3FB, 0x03);
  IoWrite8 (0x3FA, 0xC7);
  IoWrite8 (0x3FC, 0x0B);
}

STATIC
VOID
Serial (
  IN CONST CHAR8  *Text
  )
{
  UINTN  Index;
  for (Index = 0; Text[Index] != 0; Index++) {
    UINTN  Guard = 0;
    while (((IoRead8 (0x3FD) & 0x20) == 0) && (Guard++ < 100000)) {
    }
    IoWrite8 (0x3F8, (UINT8)Text[Index]);
  }
}

STATIC
VOID
SerialHex (
  IN UINT64  Value
  )
{
  CHAR8  Buffer[19];
  UINTN  Index;
  Buffer[0] = '0';
  Buffer[1] = 'x';
  for (Index = 0; Index < 16; Index++) {
    UINTN  Digit = (UINTN)((Value >> ((15 - Index) * 4)) & 0xF);
    Buffer[2 + Index] = (CHAR8)(Digit < 10 ? '0' + Digit : 'a' + (Digit - 10));
  }
  Buffer[18] = 0;
  Serial (Buffer);
}

/**
  Print an unsigned decimal integer (no library, COM1 only).  Used by the
  hardware-description log lines, where a decimal reads better than a hex dump
  (entry counts, widths, pitches).
**/
STATIC
VOID
SerialDec (
  IN UINTN  Value
  )
{
  CHAR8  Buffer[24];
  UINTN  Pos;

  Pos = sizeof (Buffer) - 1;
  Buffer[Pos] = 0;
  do {
    Buffer[--Pos] = (CHAR8)('0' + (Value % 10));
    Value /= 10;
  } while ((Value != 0) && (Pos != 0));
  Serial (&Buffer[Pos]);
}

/**
  Copy an ASCII string into a UCS-2 buffer (the encoding UEFI expects for
  LoadOptions).  Always NUL-terminates when DestChars > 0.
**/
STATIC
VOID
AsciiToUcs2 (
  OUT CHAR16       *Dest,
  IN  CONST CHAR8  *Src,
  IN  UINTN         DestChars
  )
{
  UINTN  Index;

  if ((Dest == NULL) || (DestChars == 0)) {
    return;
  }
  for (Index = 0; (Index + 1 < DestChars) && (Src[Index] != 0); Index++) {
    Dest[Index] = (CHAR16)(UINT8)Src[Index];
  }
  Dest[Index] = 0;
}

/**
  LoadFile2 handler for the initrd.  A NULL FilePath means "the whole file".
**/
STATIC
EFI_STATUS
EFIAPI
InitrdLoadFile (
  IN     EFI_LOAD_FILE2_PROTOCOL   *This,
  IN     EFI_DEVICE_PATH_PROTOCOL  *FilePath,
  IN     BOOLEAN                   BootPolicy,
  IN OUT UINTN                     *BufferSize,
  IN     VOID                      *Buffer OPTIONAL
  )
{
  if (FilePath != NULL) {
    return EFI_UNSUPPORTED;
  }
  if (mInitrdSize == 0) {
    return EFI_NOT_FOUND;
  }
  if ((Buffer == NULL) || (*BufferSize < mInitrdSize)) {
    *BufferSize = mInitrdSize;
    return EFI_BUFFER_TOO_SMALL;
  }
  CopyMem (Buffer, mInitrd, mInitrdSize);
  *BufferSize = mInitrdSize;
  return EFI_SUCCESS;
}

STATIC EFI_LOAD_FILE2_PROTOCOL  mInitrdLoadFile2 = { InitrdLoadFile };

/**
  Publish the initrd on a dedicated handle with a vendor device path carrying
  LINUX_EFI_INITRD_MEDIA_GUID.
**/
STATIC
EFI_STATUS
InstallInitrd (
  VOID
  )
{
  EFI_STATUS                 Status;
  EFI_HANDLE                 Handle = NULL;
  VENDOR_DEVICE_PATH         Vendor;
  EFI_DEVICE_PATH_PROTOCOL   End;
  UINT8                      *DevicePath;
  UINTN                      DevicePathSize;

  DevicePathSize = sizeof (VENDOR_DEVICE_PATH) + sizeof (EFI_DEVICE_PATH_PROTOCOL);
  DevicePath     = AllocatePool (DevicePathSize);
  if (DevicePath == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  ZeroMem (&Vendor, sizeof (Vendor));
  Vendor.Header.Type      = HARDWARE_DEVICE_PATH;
  Vendor.Header.SubType   = HW_VENDOR_DP;
  Vendor.Header.Length[0] = (UINT8)(sizeof (VENDOR_DEVICE_PATH) & 0xFF);
  Vendor.Header.Length[1] = (UINT8)((sizeof (VENDOR_DEVICE_PATH) >> 8) & 0xFF);
  CopyMem (&Vendor.Guid, &mInitrdMediaGuid, sizeof (EFI_GUID));

  ZeroMem (&End, sizeof (End));
  End.Type      = END_DEVICE_PATH_TYPE;
  End.SubType   = END_ENTIRE_DEVICE_PATH_SUBTYPE;
  End.Length[0] = (UINT8)(sizeof (EFI_DEVICE_PATH_PROTOCOL) & 0xFF);
  End.Length[1] = (UINT8)((sizeof (EFI_DEVICE_PATH_PROTOCOL) >> 8) & 0xFF);

  //
  // The two nodes must be contiguous in one buffer: the device-path protocol is
  // a single walkable chain, not a list of pointers.
  //
  CopyMem (DevicePath, &Vendor, sizeof (Vendor));
  CopyMem (DevicePath + sizeof (Vendor), &End, sizeof (End));

  Status = gBS->InstallProtocolInterface (
                  &Handle,
                  &gEfiDevicePathProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  DevicePath
                  );
  if (EFI_ERROR (Status)) {
    Serial ("[SELFTEST] initrd device path install failed\r\n");
    return Status;
  }
  Status = gBS->InstallProtocolInterface (
                  &Handle,
                  &gEfiLoadFile2ProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  &mInitrdLoadFile2
                  );
  if (EFI_ERROR (Status)) {
    Serial ("[SELFTEST] initrd protocol install failed\r\n");
  }
  return Status;
}

STATIC
VOID
EFIAPI
BootKernelNow (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  );

/**
  Timer notify: does the actual kernel boot.

  This is deliberately NOT done inside the ReadyToBoot notification.  Starting
  an image from a notification routine is what EDK2 warns against, and here it
  made the firmware assert in its status-code router during
  SetVirtualAddressMap ("ASSERT_EFI_ERROR (Status = Not Found)") before the
  kernel printed anything.  Returning from the notification and booting from a
  timer callback a moment later avoids that.
**/
STATIC
VOID
EFIAPI
BootKernelTimerNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  Serial ("[SELFTEST] timer fired - booting kernel\r\n");
  gBS->SetTimer (Event, TimerCancel, 0);
  BootKernelNow (NULL, NULL);
}

/**
  ReadyToBoot: arm the boot timer.  VMX is armed by then (the driver's own
  ReadyToBoot hook runs first), so the kernel will execute as a guest.
**/
STATIC
VOID
EFIAPI
BootKernel (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_STATUS  Status;
  EFI_EVENT   Timer = NULL;

  if (mKernelBootStarted) {
    Serial ("[SELFTEST] kernel boot already attempted - ignoring this notify\r\n");
    return;
  }
  mKernelBootStarted = TRUE;
  if (mKernelBootFallback != NULL) {
    //
    // The boot is being started by the other event; the fallback's job is done
    // (and a failed attempt must not be repeated behind our back).
    //
    gBS->SetTimer (mKernelBootFallback, TimerCancel, 0);
  }

  Status = gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  BootKernelTimerNotify,
                  NULL,
                  &Timer
                  );
  if (EFI_ERROR (Status)) {
    Serial ("[SELFTEST] kernel boot timer create failed\r\n");
    return;
  }
  Status = gBS->SetTimer (Timer, TimerRelative, 1000000);   // 100 ms in 100 ns units
  Serial ("[SELFTEST] SetTimer -> ");
  SerialHex ((UINT64)Status);
  Serial ("\r\n");
  Serial ("[SELFTEST] kernel boot deferred to a timer callback\r\n");
}

/**
  The real kernel boot, run from the timer callback.
**/
//
// 32-bit boot protocol, for a raw bzImage.
//
// The EFI stub lets the firmware choose where the kernel lands, and here that
// placement ended up inconsistent with the virtual mapping the decompressed
// kernel builds (the kernel ran at physical 0x224Exxx, jumped to
// 0xFFFFFFFF8124E5E0 and triple-faulted).  The boot protocol puts that control
// back in our hands: the compressed image goes exactly where the protocol says,
// the decompressor then relocates itself per its own header, and no EFI stub,
// SetVirtualAddressMap or firmware image placement is involved.
//
#define BP_BOOT_FLAG        0x1FE
#define BP_HEADER           0x202
#define BP_SETUP_SECTS      0x1F1
#define BP_TYPE_OF_LOADER   0x210
#define BP_CODE32_START     0x214
#define BP_RAMDISK_IMAGE    0x218
#define BP_RAMDISK_SIZE     0x21C
#define BP_CMD_LINE_PTR     0x228

//
// boot_params.hdr.type_of_loader: "0xFF = undefined boot loader" in the x86
// boot protocol (Documentation/arch/x86/boot.rst).  It is not cosmetic - see
// PublishTypeOfLoader().
//
#define SELFTEST_TYPE_OF_LOADER  0xFF

//
// Boot an ELF vmlinux directly.
//
// The bzImage path costs a decompression step and, more importantly, the
// decompressor changes CR3/EFER under the firmware's page tables; under VMX
// that path is not the one the local rigs proved (they booted a raw
// vmlinux image).  A raw vmlinux has neither problem: load the PT_LOAD
// segments at their physical addresses, pass boot_params in %rsi, and jump to
// e_entry in long mode with paging on.  The kernel's own startup_64 builds its
// page tables from there, and the symbols map exactly because the running
// image *is* the vmlinux.
//
STATIC UINT64  FindRsdp (VOID);
STATIC UINTN   BuildE820 (IN UINT8  *BootParams);
STATIC VOID    ExitBootServicesNow (VOID);

//
// __START_KERNEL_map and KERNEL_IMAGE_SIZE (arch/x86/include/asm/page_64_types.h).
//
#define KERNEL_MAP_BASE     0xFFFFFFFF80000000ULL
#define KERNEL_MAP_SIZE     0x40000000ULL

//
// A vmlinux has at most a handful of PT_LOAD segments (the CI kernel logs
// phnum=5); this is the bound the entry-coverage check uses.
//
#define MAX_LOAD_SEGMENTS   16

//
// boot_params.screen_info offsets (struct screen_info,
// include/uapi/linux/screen_info.h; the structure is packed and 0x40 bytes).
//
#define SI_ORIG_VIDEO_MODE    0x06
#define SI_ORIG_VIDEO_COLS    0x07
#define SI_ORIG_VIDEO_EGA_BX  0x0A
#define SI_ORIG_VIDEO_LINES   0x0E
#define SI_ORIG_VIDEO_ISVGA   0x0F
#define SI_ORIG_VIDEO_POINTS  0x10
#define SI_LFB_WIDTH          0x12
#define SI_LFB_HEIGHT         0x14
#define SI_LFB_DEPTH          0x16
#define SI_LFB_BASE           0x18
#define SI_LFB_SIZE           0x1C
#define SI_LFB_LINELENGTH     0x24
#define SI_RED_SIZE           0x26
#define SI_RED_POS            0x27
#define SI_GREEN_SIZE         0x28
#define SI_GREEN_POS          0x29
#define SI_BLUE_SIZE          0x2A
#define SI_BLUE_POS           0x2B
#define SI_RSVD_SIZE          0x2C
#define SI_RSVD_POS           0x2D
#define SI_PAGES              0x32
#define SI_VESA_ATTRIBUTES    0x34
#define SI_CAPABILITIES       0x36

// include/uapi/linux/screen_info.h
#define VIDEO_TYPE_VGAC       0x01
#define VIDEO_TYPE_VLFB       0x23

#define SELFTEST_MSR_IA32_EFER  0xC0000080ULL
#define SELFTEST_EFER_SCE       0x0001ULL
#define SELFTEST_EFER_LME       0x0100ULL
#define SELFTEST_EFER_LMA       0x0400ULL
#define SELFTEST_EFER_NXE       0x0800ULL

//
// boot_params.e820_table layout: 20-byte entries at 0x2D0, the count byte at
// 0x1E8 (struct boot_params, arch/x86/include/uapi/asm/bootparam.h).  Modern
// kernels size the zero-page array at E820_MAX_ENTRIES_ZEROPAGE = 128.
//
#define BP_E820_ENTRIES   0x1E8
#define BP_E820_TABLE     0x2D0
#define BP_E820_MAX       128

/**
  Give boot_params.screen_info a mode the kernel's console can actually use.

  Two configurations are supported, because the two boot environments this
  loader runs in differ:

  * a UEFI Graphics Output protocol instance in a linear-framebuffer pixel
    mode: fill the VESA ("VIDEO_TYPE_VLFB") fields, which is what
    CONFIG_FB_VESA consumes.  This is the OVMF rig (its GOP runs at
    1280x800x32 on the Bochs VBE adapter) and it is what makes a framebuffer
    console - and therefore a real screen capture - possible at all.
  * otherwise the firmware console is VGA text mode: describe mode 3 (80x25)
    as VIDEO_TYPE_VGAC so CONFIG_VGA_CONSOLE can take the screen.

  A zeroed screen_info is not neutral: the kernel then registers no VT console
  at all, which is why a `console=tty0' boot on this rig used to paint nothing.
**/
STATIC
VOID
FillScreenInfo (
  IN UINT8  *BootParams
  )
{
  EFI_STATUS                        Status;
  EFI_HANDLE                        *Handles = NULL;
  UINTN                             Count = 0;
  UINTN                             Index;
  EFI_GRAPHICS_OUTPUT_PROTOCOL      *Gop = NULL;
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  *Info;

  *(UINT8 *)(BootParams + SI_ORIG_VIDEO_ISVGA) = 0;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiGraphicsOutputProtocolGuid,
                  NULL,
                  &Count,
                  &Handles
                  );
  if (!EFI_ERROR (Status)) {
    for (Index = 0; Index < Count; Index++) {
      if (!EFI_ERROR (gBS->HandleProtocol (
                            Handles[Index],
                            &gEfiGraphicsOutputProtocolGuid,
                            (VOID **)&Gop
                            )))
      {
        break;
      }
      Gop = NULL;
    }
    gBS->FreePool (Handles);
  }

  if ((Gop != NULL) && (Gop->Mode != NULL) && (Gop->Mode->Info != NULL) &&
      (Gop->Mode->FrameBufferBase != 0) &&
      (Gop->Mode->Info->PixelFormat != PixelBltOnly) &&
      (Gop->Mode->Info->HorizontalResolution != 0) &&
      (Gop->Mode->Info->VerticalResolution != 0))
  {
    UINT32  LineLength;
    UINT32  Size;

    Info       = Gop->Mode->Info;
    LineLength = Info->PixelsPerScanLine * 4u;
    Size       = LineLength * Info->VerticalResolution;

    *(UINT8  *)(BootParams + SI_ORIG_VIDEO_MODE)   = 0x13;   // "graphics"
    *(UINT8  *)(BootParams + SI_ORIG_VIDEO_COLS)   = 0;
    *(UINT16 *)(BootParams + SI_ORIG_VIDEO_EGA_BX) = 3;
    *(UINT8  *)(BootParams + SI_ORIG_VIDEO_LINES)  = 0;
    *(UINT8  *)(BootParams + SI_ORIG_VIDEO_ISVGA)  = (UINT8)VIDEO_TYPE_VLFB;
    *(UINT16 *)(BootParams + SI_ORIG_VIDEO_POINTS) = 32;
    *(UINT16 *)(BootParams + SI_LFB_WIDTH)         = (UINT16)Info->HorizontalResolution;
    *(UINT16 *)(BootParams + SI_LFB_HEIGHT)        = (UINT16)Info->VerticalResolution;
    *(UINT16 *)(BootParams + SI_LFB_DEPTH)         = 32;
    *(UINT32 *)(BootParams + SI_LFB_BASE)          = (UINT32)Gop->Mode->FrameBufferBase;
    *(UINT32 *)(BootParams + SI_LFB_SIZE)          = Size;
    *(UINT16 *)(BootParams + SI_LFB_LINELENGTH)    = (UINT16)LineLength;
    //
    // The colour layout is the GOP pixel format, not a guess: one of the two
    // byte orders is what every framebuffer console driver needs to paint.
    //
    if (Info->PixelFormat == PixelBlueGreenRedReserved8BitPerColor) {
      *(UINT8 *)(BootParams + SI_RED_SIZE)   = 8;  *(UINT8 *)(BootParams + SI_RED_POS)   = 16;
      *(UINT8 *)(BootParams + SI_GREEN_SIZE) = 8;  *(UINT8 *)(BootParams + SI_GREEN_POS) = 8;
      *(UINT8 *)(BootParams + SI_BLUE_SIZE)  = 8;  *(UINT8 *)(BootParams + SI_BLUE_POS)  = 0;
    } else {
      *(UINT8 *)(BootParams + SI_RED_SIZE)   = 8;  *(UINT8 *)(BootParams + SI_RED_POS)   = 0;
      *(UINT8 *)(BootParams + SI_GREEN_SIZE) = 8;  *(UINT8 *)(BootParams + SI_GREEN_POS) = 8;
      *(UINT8 *)(BootParams + SI_BLUE_SIZE)  = 8;  *(UINT8 *)(BootParams + SI_BLUE_POS)  = 16;
    }
    *(UINT8 *)(BootParams + SI_RSVD_SIZE) = 8;
    *(UINT8 *)(BootParams + SI_RSVD_POS)  = 24;
    *(UINT16 *)(BootParams + SI_PAGES)    = (UINT16)((Size + 0xFFFFu) >> 16);
    *(UINT16 *)(BootParams + SI_VESA_ATTRIBUTES) = 0x0007;   // 8/16/32 bpp, graphics
    Serial ("[SELFTEST] screen_info: VESA LFB ");
    SerialDec ((UINTN)Info->HorizontalResolution);
    Serial ("x");
    SerialDec ((UINTN)Info->VerticalResolution);
    Serial ("x32 lfb=");
    SerialHex ((UINT64)Gop->Mode->FrameBufferBase);
    Serial (" pitch=");
    SerialDec ((UINTN)LineLength);
    Serial (" (GOP) - framebuffer console possible\r\n");
    return;
  }

  //
  // VGA text mode 3: the release-candidate/DUET chain leaves the display here.
  //
  *(UINT8  *)(BootParams + SI_ORIG_VIDEO_MODE)   = 3;
  *(UINT8  *)(BootParams + SI_ORIG_VIDEO_COLS)   = 80;
  *(UINT16 *)(BootParams + SI_ORIG_VIDEO_EGA_BX) = 3;
  *(UINT8  *)(BootParams + SI_ORIG_VIDEO_LINES)  = 25;
  *(UINT8  *)(BootParams + SI_ORIG_VIDEO_ISVGA)  = (UINT8)VIDEO_TYPE_VGAC;
  *(UINT16 *)(BootParams + SI_ORIG_VIDEO_POINTS) = 16;
  Serial ("[SELFTEST] screen_info: VGA text 80x25 (no GOP linear framebuffer) - "
          "the kernel's console is ttyS0 only\r\n");
}

/**
  Make sure the CPU's EFER already carries the bits Linux's early boot sets.

  Why this is a loader job and not the kernel's: a Linux x86-64 vmlinux enables
  EFER.SCE and EFER.NXE in `common_startup_64' (arch/x86/kernel/head_64.S,
  "Setup EFER"), and *in the same instruction sequence* it sets
  `early_pmd_flags |= _PAGE_NX'.  The very next page the kernel maps - the
  boot_params it reads through __va() in copy_bootdata() - is mapped by the
  early #PF handler with those flags.  If the WRMSR has not really taken effect
  in the processor when that mapping is installed, PTE bit 63 is a *reserved
  bit* and the retried access faults forever: the guest loops in
  early_idt_handler_common/do_early_exception with no console, no triple fault
  and no VM exit, which is indistinguishable from a hang.

  A bzImage boot never depends on that WRMSR: the decompressor has already set
  NXE natively (arch/x86/boot/compressed/head_64.S set_efer).  A raw vmlinux
  boot has no decompressor, and the firmware's EFER here is 0x500 (LME|LMA) -
  measured: the driver logs `MODE EFER ... b=0x500' for this handoff - so the
  kernel's own WRMSR is the first time NXE is ever requested, and under VMX
  that WRMSR is intercepted and emulated rather than executed.

  Setting the bits here is free and exact: it is the same value the kernel is
  about to write, while the CPU is still native (this runs before
  ExitBootServices, hence before the driver's deferred VMLAUNCH).  The kernel's
  `cmpl %edx,%eax; je' then skips its own WRMSR instead of depending on the
  emulation path.
**/
STATIC
VOID
PrepareEferForHandoff (
  VOID
  )
{
  UINT32  Eax;
  UINT32  Ebx;
  UINT32  Ecx;
  UINT32  Edx;
  UINT64  Efer;
  UINT64  NewEfer;

  Efer = AsmReadMsr64 (SELFTEST_MSR_IA32_EFER);
  AsmCpuid (0x80000001, &Eax, &Ebx, &Ecx, &Edx);

  NewEfer = Efer | SELFTEST_EFER_SCE;
  if ((Edx & BIT20) != 0) {
    NewEfer |= SELFTEST_EFER_NXE;
  }

  Serial ("[SELFTEST] EFER: ");
  SerialHex (Efer);
  Serial (" -> ");
  SerialHex (NewEfer);
  if (NewEfer == Efer) {
    Serial (" (already SCE|NXE)");
  } else {
    AsmWriteMsr64 (SELFTEST_MSR_IA32_EFER, NewEfer);
    Serial (" (SCE");
    if ((Edx & BIT20) != 0) {
      Serial (",NXE");
    } else {
      Serial (" - CPUID says no NX support, NXE not set");
    }
    Serial (") - native WRMSR before ExitBootServices");
  }
  Serial ("\r\n");
}

/**
  Publish boot_params.hdr.type_of_loader - the field that decides whether the
  kernel accepts the initrd this loader published at all.

  MEASURED, and the reason the 2026-12-08 Linux arms booted the kernel and then
  panicked instead of reaching /init: arch/x86/kernel/setup.c (6.10.14) gates
  *both* initrd paths on it -

    static void __init early_reserve_initrd(void)
    {
      ...
      if (!boot_params.hdr.type_of_loader || !ramdisk_image || !ramdisk_size)
        return;                 // "No initrd provided by bootloader"
    }

  and reserve_initrd() opens with the same test.  A raw vmlinux carries no
  setup header for a boot loader to stamp, so this field was zero and the
  kernel silently discarded a valid ramdisk_image/ramdisk_size: no
  "RAMDISK: [mem ...]" line, no initramfs unpack, and 3 s later
  "Kernel panic - not syncing: VFS: Unable to mount root fs on unknown-block(0,0)".
  Every value the loader published was correct; the flag saying "a boot loader
  provided them" was missing.

  0xFF is the boot protocol's "undefined boot loader" value
  (Documentation/arch/x86/boot.rst); the kernel only tests the field for zero.
**/
STATIC
VOID
PublishTypeOfLoader (
  IN UINT8  *BootParams
  )
{
  *(UINT8 *)(BootParams + BP_TYPE_OF_LOADER) = SELFTEST_TYPE_OF_LOADER;
}

/**
  Print the handoff description the kernel is about to receive.

  Every line here is the loader proving what it passed, because the kernel
  cannot be asked until it prints: the command line pointer and its exact bytes,
  the initrd image/size, the e820 entry count with each entry, and screen_info.
**/
STATIC
VOID
LogBootParams (
  IN UINT8   *BootParams,
  IN UINT32   CmdLinePhys,
  IN UINT32   RamdiskImage,
  IN UINT32   RamdiskSize
  )
{
  UINTN  Index;
  UINT8  Entries;

  Serial ("[SELFTEST] boot_params=");
  SerialHex ((UINT64)(UINTN)BootParams);
  Serial (" hdr.version=");
  SerialHex ((UINT64)*(UINT16 *)(BootParams + 0x206));
  Serial (" hdr.type_of_loader=");
  SerialHex ((UINT64)*(UINT8 *)(BootParams + BP_TYPE_OF_LOADER));
  Serial (" hdr.code32_start=");
  SerialHex ((UINT64)*(UINT32 *)(BootParams + 0x214));
  Serial (" cmd_line_ptr=");
  SerialHex ((UINT64)CmdLinePhys);
  Serial ("\r\n");
  Serial ("[SELFTEST] cmdline -> ");
  Serial ((CHAR8 *)(UINTN)CmdLinePhys);
  Serial ("\r\n");
  Serial ("[SELFTEST] initrd: image=");
  SerialHex ((UINT64)RamdiskImage);
  Serial (" size=");
  SerialHex ((UINT64)RamdiskSize);
  Serial (" (passed in boot_params; no initrd= on the command line)\r\n");
  Serial ("[SELFTEST] boot_params.hdr.ramdisk_image=");
  SerialHex ((UINT64)*(UINT32 *)(BootParams + 0x218));
  Serial (" ramdisk_size=");
  SerialHex ((UINT64)*(UINT32 *)(BootParams + 0x21C));
  Serial (" acpi_rsdp=");
  SerialHex (*(UINT64 *)(BootParams + 0x70));
  Serial ("\r\n");

  Entries = *(UINT8 *)(BootParams + BP_E820_ENTRIES);
  Serial ("[SELFTEST] e820_table: ");
  SerialDec ((UINTN)Entries);
  Serial (" entries (zero-page capacity 128)\r\n");
  for (Index = 0; Index < Entries && Index < 40; Index++) {
    UINT8  *E = BootParams + BP_E820_TABLE + Index * 20;
    Serial ("[SELFTEST] e820[");
    SerialDec (Index);
    Serial ("] base=");
    SerialHex (*(UINT64 *)(E + 0));
    Serial (" len=");
    SerialHex (*(UINT64 *)(E + 8));
    Serial (" type=");
    SerialDec ((UINTN)*(UINT32 *)(E + 16));
    Serial ("\r\n");
  }
}

/**
  Translate an ELF64 e_entry into the physical address the CPU must jump to.

  A Linux x86-64 vmlinux is linked with `ENTRY(phys_startup_64)` and
  `phys_startup_64 = ABSOLUTE(startup_64 - __START_KERNEL_map)`, so **e_entry
  is already physical**.  That is what the CI kernel logs:
  `[SELFTEST] vmlinux: entry=0x0000000010000000` for
  CONFIG_PHYSICAL_START=0x10000000.  An image built with a virtual entry (the
  local synthetic stubs used the kernel-map form, 0xffffffff81…/0xffffffff90…)
  must have the kernel-map base removed once.

  Subtracting the kernel-map base from an entry that is already physical maps
  0x10000000 to 0x90000000 - outside the guest's RAM - and the guest triple
  faults on its first instruction fetch, before the kernel executes anything.
  Accept exactly the two documented forms and refuse everything else.

  @param[in]  Entry     ELF64 e_entry.
  @param[out] Physical  Physical jump target on success.

  @retval TRUE   Entry was physical or kernel-map virtual; Physical is valid.
  @retval FALSE  Entry is neither; the caller must not jump.
**/
STATIC
BOOLEAN
ElfEntryToPhysical (
  IN  UINT64  Entry,
  OUT UINT64  *Physical
  )
{
  if (Physical == NULL) {
    return FALSE;
  }
  if ((Entry >= KERNEL_MAP_BASE) && (Entry < (KERNEL_MAP_BASE + KERNEL_MAP_SIZE))) {
    *Physical = Entry - KERNEL_MAP_BASE;
    return TRUE;
  }
  if (Entry < 0x100000000ULL) {
    *Physical = Entry;
    return TRUE;
  }
  return FALSE;
}

//
// Vectors for the transition above, run once at loader entry.  The regression
// this exists for: a physical e_entry must pass through unchanged.  A failure
// is loud on COM1 (the Linux arms' capture) rather than a silent triple fault.
//
STATIC
UINTN
ElfEntrySelfTest (
  VOID
  )
{
  STATIC CONST struct {
    UINT64   Entry;
    BOOLEAN  Accept;
    UINT64   Physical;
  } Vectors[] = {
    // The CI vmlinux (CONFIG_PHYSICAL_START=0x10000000): physical, unchanged.
    { 0x0000000010000000ULL, TRUE,  0x0000000010000000ULL },
    // A low physical entry is valid too.
    { 0x0000000000100000ULL, TRUE,  0x0000000000100000ULL },
    // Kernel-map virtual entry forms (local synthetic stubs).
    { 0xFFFFFFFF90000000ULL, TRUE,  0x0000000010000000ULL },
    { 0xFFFFFFFF81000000ULL, TRUE,  0x0000000001000000ULL },
    // Neither physical below 4 GiB nor inside the kernel map: refuse.
    { 0x0000000100000000ULL, FALSE, 0 },
    { 0xFFFFFFFF00000000ULL, FALSE, 0 },
  };
  UINTN  Index;
  UINTN  Failures = 0;

  for (Index = 0; Index < ARRAY_SIZE (Vectors); Index++) {
    UINT64   Physical = 0;
    BOOLEAN  Accept   = ElfEntryToPhysical (Vectors[Index].Entry, &Physical);
    BOOLEAN  Ok       = (BOOLEAN)(Accept == Vectors[Index].Accept);

    if (Ok && Accept) {
      Ok = (BOOLEAN)(Physical == Vectors[Index].Physical);
    }
    if (!Ok) {
      Failures++;
      Serial ("[SELFTEST] ELF entry vector FAILED: e_entry=0x");
      SerialHex (Vectors[Index].Entry);
      Serial (" accepted=");
      SerialHex ((UINT64)(Accept ? 1 : 0));
      Serial (" physical=0x");
      SerialHex (Physical);
      Serial ("\r\n");
    }
  }
  Serial ("[SELFTEST] ELF entry translation: ");
  SerialHex ((UINT64)(ARRAY_SIZE (Vectors) - Failures));
  Serial ("/");
  SerialHex ((UINT64)ARRAY_SIZE (Vectors));
  Serial (" vectors OK\r\n");
  return Failures;
}

STATIC
BOOLEAN
BootVmlinux (
  IN UINT8   *Image,
  IN UINT32   Size
  )
{
  UINT64      Entry;
  UINT64      PhysEntry = 0;
  UINT64      SegStart[MAX_LOAD_SEGMENTS];
  UINT64      SegEnd[MAX_LOAD_SEGMENTS];
  UINTN       SegCount = 0;
  UINTN       PhOff;
  UINTN       PhNum;
  UINTN       PhEntSize;
  UINTN       i;
  UINT8      *BootParams;
  EFI_PHYSICAL_ADDRESS  BootParamsPhys = 0x10000;
  EFI_PHYSICAL_ADDRESS  CmdLinePhys    = 0x20000;
  EFI_PHYSICAL_ADDRESS  StackPhys      = 0x30000;
  EFI_PHYSICAL_ADDRESS  Addr;
  EFI_STATUS            Status;
  UINT64                Rsdp;
  UINTN                 CmdLen;
  UINTN                 Len;
  UINTN                 d;

  Entry     = *(UINT64 *)(Image + 0x18);           // e_entry
  PhOff     = *(UINT64 *)(Image + 0x20);           // e_phoff
  PhEntSize = *(UINT16 *)(Image + 0x36);           // e_phentsize
  PhNum     = *(UINT16 *)(Image + 0x38);           // e_phnum
  Serial ("[SELFTEST] vmlinux: entry=");
  SerialHex (Entry);
  Serial (" phnum=");
  SerialHex ((UINT64)PhNum);
  Serial ("\r\n");
  for (i = 0; i < PhNum; i++) {
    UINTN   Ph    = PhOff + i * PhEntSize;
    UINT32  Type  = *(UINT32 *)(Image + Ph + 0x00);
    UINT64  Off   = *(UINT64 *)(Image + Ph + 0x08);
    UINT64  PAddr = *(UINT64 *)(Image + Ph + 0x18);
    UINT64  VAddr = *(UINT64 *)(Image + Ph + 0x10);
    UINT64  FileSz = *(UINT64 *)(Image + Ph + 0x20);
    UINT64  MemSz = *(UINT64 *)(Image + Ph + 0x28);
    UINT64  Phys;
    if (Type != 1) {                                // PT_LOAD
      continue;
    }
    Phys = (PAddr != 0) ? PAddr : (VAddr - KERNEL_MAP_BASE);
    if (Phys + MemSz > 0xFFFFFFFFULL || Off + FileSz > Size) {
      Serial ("[SELFTEST] vmlinux: segment out of range\r\n");
      return FALSE;
    }
    CopyMem ((VOID *)(UINTN)Phys, Image + Off, (UINTN)FileSz);
    if (MemSz > FileSz) {
      ZeroMem ((VOID *)(UINTN)(Phys + FileSz), (UINTN)(MemSz - FileSz));
    }
    if (SegCount < MAX_LOAD_SEGMENTS) {
      SegStart[SegCount] = Phys;
      SegEnd[SegCount]   = Phys + MemSz;
      SegCount++;
    }
  }
  //
  // The entry invariant.  e_entry is physical on a real vmlinux and must be
  // used as-is; only a kernel-map virtual entry loses the base, once.  Then
  // the result MUST be inside a PT_LOAD segment we just loaded: jumping into
  // an address nothing covers is a triple fault on the first instruction
  // fetch, with no way to tell it apart from a guest fault (the 2026-12-07
  // CI failure: e_entry=0x10000000 was mapped to 0x90000000 and the guest
  // died before startup_64 executed a single instruction).
  //
  if (!ElfEntryToPhysical (Entry, &PhysEntry)) {
    Serial ("[SELFTEST] vmlinux: e_entry=0x");
    SerialHex (Entry);
    Serial (" is neither physical below 4 GiB nor inside the kernel map - "
            "refusing to jump\r\n");
    return FALSE;
  }
  for (i = 0; i < SegCount; i++) {
    if ((PhysEntry >= SegStart[i]) && (PhysEntry < SegEnd[i])) {
      break;
    }
  }
  if (i == SegCount) {
    Serial ("[SELFTEST] vmlinux: entry 0x");
    SerialHex (PhysEntry);
    Serial (" is not covered by any PT_LOAD segment - refusing to jump\r\n");
    return FALSE;
  }
  Serial ("[SELFTEST] vmlinux: jump -> ");
  SerialHex (PhysEntry);
  Serial (" (e_entry=");
  SerialHex (Entry);
  Serial (")\r\n");
  //
  // The low pages are reserved before ExitBootServices so the guest cannot
  // reuse them for its own boot_params/cmdline/stack.
  //
  // Two address windows are tried.  OVMF exposes 0x10000/0x20000/0x30000 and
  // that is the historical layout; DUET - the legacy-BIOS firmware the
  // release-candidate boot-menu image ships - does not publish 0x10000 as
  // conventional memory, and AllocatePages(AllocateAddress) there fails with
  // "ConvertPages: failed to find range 10000 - 10FFF".  Measured on the
  // boot-menu rig, where the menu starts this loader after ExitBootServices
  // has already been signalled.  The second window stays below 640 KiB, which
  // is all the boot protocol's zero page needs; the kernel is entered with
  // boot_params in %rsi, not at a fixed address.
  //
  {
    UINTN  Window;
    UINT64 Bases[2][3] = {
      { 0x10000, 0x20000, 0x30000 },
      { 0x90000, 0x91000, 0x92000 },
    };

    Status = EFI_NOT_FOUND;
    for (Window = 0; Window < 2; Window++) {
      Addr  = 0;
      Status = EFI_SUCCESS;
      for (i = 0; i < 3; i++) {
        Addr = (EFI_PHYSICAL_ADDRESS)Bases[Window][i];
        Status = gBS->AllocatePages (AllocateAddress, EfiReservedMemoryType, 1, &Addr);
        if (EFI_ERROR (Status)) {
          break;
        }
      }
      if (!EFI_ERROR (Status)) {
        BootParamsPhys = (EFI_PHYSICAL_ADDRESS)Bases[Window][0];
        CmdLinePhys    = (EFI_PHYSICAL_ADDRESS)Bases[Window][1];
        StackPhys      = (EFI_PHYSICAL_ADDRESS)Bases[Window][2];
        if (Window != 0) {
          Serial ("[SELFTEST] vmlinux: low pages at the 0x90000 window (0x10000 unavailable)\r\n");
        }
        break;
      }
    }
    if (EFI_ERROR (Status)) {
      //
      // Neither low window is allocatable as reserved memory.  DUET's DXE
      // core refuses both (measured: "ConvertPages: failed to find range
      // 10000" and then "Incompatible memory types" at 0x90000), so fall back
      // to any three reserved pages below 4 GiB.  The x86-64 boot protocol
      // receives boot_params in %rsi and copies it into the kernel's own
      // static zero page immediately, so the zero page does *not* have to sit
      // below 1 MiB when the entry is the 64-bit one - only the real-mode
      // trampoline needs a low address, and this loader never uses it.
      //
      Addr = 0;
      Status = gBS->AllocatePages (AllocateAnyPages, EfiReservedMemoryType, 3, &Addr);
      if (!EFI_ERROR (Status)) {
        BootParamsPhys = Addr;
        CmdLinePhys    = Addr + 0x1000;
        StackPhys      = Addr + 0x2000;
        Serial ("[SELFTEST] vmlinux: low pages unavailable - boot_params at ");
        SerialHex ((UINT64)Addr);
        Serial (" (64-bit entry, boot_params in %rsi)\r\n");
      }
    }
    if (EFI_ERROR (Status)) {
      Serial ("[SELFTEST] vmlinux: low page allocation failed at ");
      SerialHex ((UINT64)Addr);
      Serial ("\r\n");
      return FALSE;
    }
  }
  //
  // boot_params: cmdline, initrd, e820, ACPI RSDP.  The kernel is entered at
  // its ELF entry with paging on, so this is the only description it gets.
  //
  BootParams = (UINT8 *)(UINTN)BootParamsPhys;
  ZeroMem (BootParams, 4096);
  //
  // A raw vmlinux has no setup header; the kernel still reads the standard
  // boot_params header fields, so provide the ones a boot loader would.
  //
  *(UINT16 *)(BootParams + BP_BOOT_FLAG)   = 0xAA55;
  *(UINT32 *)(BootParams + BP_HEADER)      = 0x53726448;   // "HdrS"
  *(UINT16 *)(BootParams + 0x206)          = 0x020F;
  *(UINT8  *)(BootParams + BP_SETUP_SECTS) = 0;
  //
  // "A boot loader provided this initrd."  Without it the kernel drops the
  // ramdisk_image/ramdisk_size below on the floor - see PublishTypeOfLoader().
  //
  PublishTypeOfLoader (BootParams);
  ZeroMem ((VOID *)(UINTN)CmdLinePhys, 4096);
  CmdLen = AsciiStrLen (mCmdLine) + 1;
  if (CmdLen > 1024) {
    CmdLen = 1024;
  }
  CopyMem ((VOID *)(UINTN)CmdLinePhys, mCmdLine, CmdLen);
  Rsdp = FindRsdp ();
  if (Rsdp != 0) {
    *(UINT64 *)(BootParams + 0x70) = Rsdp;
    Len = AsciiStrLen ((CHAR8 *)(UINTN)CmdLinePhys);
    AsciiStrCpyS ((CHAR8 *)(UINTN)CmdLinePhys + Len, 1024 - Len, " acpi_rsdp=0x");
    Len += 12;
    for (d = 0; d < 16; d++) {
      UINTN  Nib = (UINTN)((Rsdp >> (60 - 4 * d)) & 0xF);
      ((CHAR8 *)(UINTN)CmdLinePhys)[Len + d] =
        (CHAR8)(Nib < 10 ? ('0' + Nib) : ('a' + Nib - 10));
    }
    ((CHAR8 *)(UINTN)CmdLinePhys)[Len + 16] = 0;
    Serial ("[SELFTEST] acpi rsdp -> ");
    SerialHex (Rsdp);
    Serial ("\r\n");
  } else {
    Serial ("[SELFTEST] acpi rsdp not found - the kernel will run without ACPI\r\n");
  }
  *(UINT32 *)(BootParams + BP_CMD_LINE_PTR)  = (UINT32)CmdLinePhys;
  *(UINT32 *)(BootParams + BP_CODE32_START)  = (UINT32)PhysEntry;
  *(UINT32 *)(BootParams + BP_RAMDISK_IMAGE) = (UINT32)(UINTN)mInitrd;
  *(UINT32 *)(BootParams + BP_RAMDISK_SIZE)  = (UINT32)mInitrdSize;
  BuildE820 (BootParams);
  //
  // Observable handoff.  Everything below this point runs with interrupts and
  // boot services gone, so the loader cannot ask the kernel anything: these
  // lines are the loader's proof of exactly what the kernel was handed
  // (command line bytes, initrd image/size, every e820 entry, screen_info) and
  // they are the first 50 COM1 lines of the Linux arms' capture.
  //
  LogBootParams (BootParams, (UINT32)CmdLinePhys,
                 (UINT32)(UINTN)mInitrd, (UINT32)mInitrdSize);
  FillScreenInfo (BootParams);
  //
  // Native EFER programming: a raw vmlinux boot has no decompressor to have set
  // EFER.NXE before the kernel's own WRMSR, and that WRMSR is intercepted under
  // VMX.  See PrepareEferForHandoff().  Must stay before ExitBootServicesNow():
  // the deferred VMLAUNCH inside it makes everything after a guest.
  //
  PrepareEferForHandoff ();
  //
  // Leave boot services before jumping, exactly as the bzImage path does.
  // This is what triggers the driver's deferred VMLAUNCH: its gBS->
  // ExitBootServices wrapper runs inside this call, VMLAUNCHes the BSP and
  // returns to the firmware implementation.  Without it a raw-vmlinux boot
  // jumps into the kernel with the BSP still native while the APs are already
  // in VMX non-root - the split machine the driver's fail-stop exists to
  // prevent - and the S3/x2APIC arms never reach the launch gate at all.
  // Everything after this point is CPU instructions and COM1 port I/O only.
  //
  ExitBootServicesNow ();
  Serial ("[SELFTEST] vmlinux: boot_params ready, jumping to the kernel entry (paging on)\r\n");
  AsmJumpKernel64 ((UINT32)PhysEntry,
                   (UINT32)BootParamsPhys,
                   (UINT32)(StackPhys + 0x1000 - 16));
  return TRUE;
}
STATIC
BOOLEAN
IsElf64 (
  IN UINT8   *Image,
  IN UINT32   Size
  )
{
  if (Size < 64) {
    return FALSE;
  }
  return (BOOLEAN)(Image[0] == 0x7F && Image[1] == 'E' && Image[2] == 'L' &&
                   Image[3] == 'F' && Image[4] == 2 &&
                   *(UINT16 *)(Image + 0x12) == 0x3E);   // e_machine == EM_X86_64
}
//
// Fill boot_params.e820_table from the EFI memory map.
//
STATIC
UINT32
EfiTypeToE820 (
  IN UINT32  Type
  )
{
  switch (Type) {
    case EfiConventionalMemory:
    case EfiLoaderCode:
    case EfiLoaderData:
    case EfiBootServicesCode:
    case EfiBootServicesData:
    case EfiRuntimeServicesCode:
    case EfiRuntimeServicesData:
      return 1;   // usable
    case EfiACPIReclaimMemory:
      return 3;   // ACPI reclaimable
    case EfiACPIMemoryNVS:
      return 4;   // ACPI NVS
    default:
      return 2;   // reserved
  }
}
//
// Find the ACPI RSDP and hand its physical address to the kernel.
//
// A kernel entered from a bootloader cannot scan for it the way a BIOS-booted one
// does, so it needs boot_params.hdr.acpi_rsdp_addr (offset 0x70) filled in.  Without
// it the kernel reports "ACPI MADT or MP tables are not detected", disables SMP and
// falls back to virtual-wire interrupts - which is exactly what we saw.
//
STATIC
UINT64
FindRsdp (
  VOID
  )
{
  UINTN  i;
  UINTN  Addr;
  UINT8 *P;
  UINT8  Sum;
  UINTN  k;
  if (gST != NULL && gST->ConfigurationTable != NULL) {
    for (i = 0; i < gST->NumberOfTableEntries; i++) {
      if (CompareGuid (&gST->ConfigurationTable[i].VendorGuid, &gEfiAcpi20TableGuid) ||
          CompareGuid (&gST->ConfigurationTable[i].VendorGuid, &gEfiAcpi10TableGuid)) {
        return (UINT64)(UINTN)gST->ConfigurationTable[i].VendorTable;
      }
    }
  }
  for (Addr = 0xE0000; Addr < 0x100000; Addr += 16) {
    P = (UINT8 *)Addr;
    if (P[0] != (UINT8)'R' || P[1] != (UINT8)'S' || P[2] != (UINT8)'D' ||
        P[3] != (UINT8)' ' || P[4] != (UINT8)'P' || P[5] != (UINT8)'T' ||
        P[6] != (UINT8)'R' || P[7] != (UINT8)' ') {
      continue;
    }
    Sum = 0;
    for (k = 0; k < 20; k++) {
      Sum = (UINT8)(Sum + P[k]);
    }
    if (Sum == 0) {
      return (UINT64)Addr;
    }
  }
  return 0;
}
STATIC
UINTN
BuildE820 (
  IN UINT8  *BootParams
  )
{
  EFI_STATUS             Status;
  UINTN                  Size = 0;
  UINTN                  MapKey = 0;
  UINTN                  DescSize = 0;
  UINT32                 DescVer = 0;
  EFI_MEMORY_DESCRIPTOR  *Map = NULL;
  EFI_MEMORY_DESCRIPTOR  *D;
  UINTN                  Count;
  UINTN                  i;
  UINTN                  Out = 0;
  Status = gBS->GetMemoryMap (&Size, NULL, &MapKey, &DescSize, &DescVer);
  if (Status != EFI_BUFFER_TOO_SMALL || DescSize == 0) {
    return 0;
  }
  Size += 8 * DescSize;
  Status = gBS->AllocatePool (EfiLoaderData, Size, (VOID **)&Map);
  if (EFI_ERROR (Status)) {
    return 0;
  }
  Status = gBS->GetMemoryMap (&Size, Map, &MapKey, &DescSize, &DescVer);
  if (EFI_ERROR (Status)) {
    return 0;
  }
  Count = Size / DescSize;
  for (i = 0; i < Count && Out < BP_E820_MAX; i++) {
    UINT64  Start;
    UINT64  Len;
    UINT8  *E;
    D = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Map + i * DescSize);
    if (D->NumberOfPages == 0) {
      continue;
    }
    Start = D->PhysicalStart;
    Len   = (UINT64)D->NumberOfPages * 4096ULL;
    if (Start >= 0x100000000ULL) {          // the kernel's e820 is 64-bit, but
      continue;                             // nothing above 4 GB is usable here
    }
    if (Start + Len > 0x100000000ULL) {
      Len = 0x100000000ULL - Start;
    }
    E = BootParams + BP_E820_TABLE + Out * 20;
    *(UINT64 *)(E + 0)  = Start;
    *(UINT64 *)(E + 8)  = Len;
    *(UINT32 *)(E + 16) = EfiTypeToE820 (D->Type);
    Out++;
  }
  *(UINT8 *)(BootParams + BP_E820_ENTRIES) = (UINT8)Out;
  Serial ("[SELFTEST] e820: ");
  SerialHex ((UINT64)Out);
  Serial (" entries from the EFI memory map\r\n");
  return Out;
}
STATIC
BOOLEAN
IsBzImage (
  IN UINT8   *Image,
  IN UINT32   Size
  )
{
  if (Size < 0x220) {
    return FALSE;
  }
  return (*(UINT16 *)(Image + BP_BOOT_FLAG) == 0xAA55) &&
         (Image[BP_HEADER] == 'H') && (Image[BP_HEADER + 1] == 'd') &&
         (Image[BP_HEADER + 2] == 'r') && (Image[BP_HEADER + 3] == 'S');
}

STATIC
VOID
ExitBootServicesNow (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       MapSize;
  UINT8       *Map = NULL;
  UINTN       MapKey;
  UINTN       DescSize;
  UINT32      DescVer;
  UINTN       Attempt;

  for (Attempt = 0; Attempt < 8; Attempt++) {
    MapSize = 0;
    Status = gBS->GetMemoryMap (&MapSize, NULL, &MapKey, &DescSize, &DescVer);
    if (Status == EFI_BUFFER_TOO_SMALL) {
      MapSize += 4 * DescSize;
      if (Map != NULL) {
        FreePool (Map);
      }
      Map = AllocatePool (MapSize);
      if (Map == NULL) {
        return;
      }
      Status = gBS->GetMemoryMap (&MapSize, (EFI_MEMORY_DESCRIPTOR *)Map, &MapKey,
                                  &DescSize, &DescVer);
    }
    if (EFI_ERROR (Status)) {
      return;
    }
    Status = gBS->ExitBootServices (gImageHandle, MapKey);
    if (!EFI_ERROR (Status)) {
      Serial ("[SELFTEST] ExitBootServices done\r\n");
      return;
    }
    Serial ("[SELFTEST] ExitBootServices retry\r\n");
  }
}

STATIC
BOOLEAN
BootBzImage (
  IN UINT8   *Image,
  IN UINT32   Size
  )
{
  EFI_STATUS            Status;
  EFI_PHYSICAL_ADDRESS  BootParamsPhys = 0x10000;
  EFI_PHYSICAL_ADDRESS  CmdLinePhys    = 0x20000;
  EFI_PHYSICAL_ADDRESS  StackPhys      = 0x30000;
  EFI_PHYSICAL_ADDRESS  KernelPhys     = 0x100000;
  UINT8                 SetupSects;
  UINT32                SetupBytes;
  UINT32                KernelBytes;
  UINT32                Code32;
  UINT8                 *BootParams;
  UINTN                 i;

  //
  // An ELF payload is a vmlinux: boot it directly, with no decompression step
  // and with its symbols matching the running image.
  //
  if (IsElf64 (Image, Size)) {
    Serial ("[SELFTEST] payload is an ELF64 vmlinux\r\n");
    return BootVmlinux (Image, Size);
  }

  if (!IsBzImage (Image, Size)) {
    return FALSE;
  }

  SetupSects = Image[BP_SETUP_SECTS];
  if (SetupSects == 0) {
    SetupSects = 4;
  }
  SetupBytes = ((UINT32)SetupSects + 1) * 512;
  if (SetupBytes >= Size) {
    Serial ("[SELFTEST] bzImage: bad setup size\r\n");
    return FALSE;
  }
  KernelBytes = Size - SetupBytes;
  Code32      = *(UINT32 *)(Image + BP_CODE32_START);
  if (Code32 == 0) {
    Code32 = 0x100000;
  }

  Serial ("[SELFTEST] bzImage: setup=");
  SerialHex (SetupBytes);
  Serial (" kernel=");
  SerialHex (KernelBytes);
  Serial (" entry=");
  SerialHex (Code32);
  Serial (" initrd=");
  SerialHex (mInitrdSize);
  Serial ("\r\n");

  //
  // Everything below is reserved memory: none of it may be reclaimed once the
  // guest takes over.
  //
  for (i = 0; i < 3; i++) {
    EFI_PHYSICAL_ADDRESS  Addr;
    Addr = (i == 0) ? BootParamsPhys : ((i == 1) ? CmdLinePhys : StackPhys);
    Status = gBS->AllocatePages (AllocateAddress, EfiReservedMemoryType, 1, &Addr);
    if (EFI_ERROR (Status)) {
      Serial ("[SELFTEST] bzImage: low page allocation failed at ");
      SerialHex ((UINT64)Addr);
      Serial (" status=");
      SerialHex ((UINT64)Status);
      Serial ("\r\n");
      return FALSE;
    }
  }
  //
  // The compressed image and the decompressed kernel must NOT occupy the same
  // address: the decompressor reads the compressed stream while writing the
  // output.  pref_address (setup header 0x258) is the *output* address the
  // kernel was linked for (CONFIG_PHYSICAL_START); reserve that region, then
  // place the compressed image somewhere else below 1 GiB and point
  // code32_start at it.
  //
  if ((*(UINT16 *)(Image + 0x234) & 0x0001) == 0) {
    Serial ("[SELFTEST] bzImage: kernel is not relocatable\r\n");
    return FALSE;
  }
  {
    EFI_PHYSICAL_ADDRESS  Pref     = (EFI_PHYSICAL_ADDRESS)(*(UINT32 *)(Image + 0x258));
    EFI_PHYSICAL_ADDRESS  Output   = Pref;
    EFI_PHYSICAL_ADDRESS  Input    = 0x40000000;
    UINTN                 InitSize = *(UINT32 *)(Image + 0x260);
    UINTN                 OutPages = EFI_SIZE_TO_PAGES ((InitSize > KernelBytes) ? InitSize : KernelBytes);
    UINTN                 InPages  = EFI_SIZE_TO_PAGES (KernelBytes);

    if ((Pref < 0x100000) || ((Pref & 0x1FFFFF) != 0) ||
        EFI_ERROR (gBS->AllocatePages (AllocateAddress, EfiReservedMemoryType,
                                       OutPages, &Output))) {
      Serial ("[SELFTEST] bzImage: cannot reserve the decompression output at ");
      SerialHex ((UINT64)Pref);
      Serial ("\r\n");
      return FALSE;
    }
    if (EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType,
                                       InPages + 512, &Input))) {
      Serial ("[SELFTEST] bzImage: input allocation failed\r\n");
      return FALSE;
    }
    KernelPhys = (Input + 0x1FFFFF) & ~((EFI_PHYSICAL_ADDRESS)0x1FFFFF);
    if ((KernelPhys < Output + (EFI_PHYSICAL_ADDRESS)OutPages * 4096) &&
        (KernelPhys + (EFI_PHYSICAL_ADDRESS)InPages * 4096 > Output)) {
      Serial ("[SELFTEST] bzImage: input and output overlap - refusing\r\n");
      return FALSE;
    }
    Code32 = (UINT32)KernelPhys;
    Serial ("[SELFTEST] bzImage: output=");
    SerialHex ((UINT64)Output);
    Serial (" input=");
    SerialHex ((UINT64)KernelPhys);
    Serial ("\r\n");
  }

  BootParams = (UINT8 *)(UINTN)BootParamsPhys;
  ZeroMem (BootParams, 4096);
  CopyMem (BootParams, Image, (SetupBytes < 4096) ? SetupBytes : 4096);
  //
  // The image's own setup header has type_of_loader == 0 (nothing has booted it
  // yet), which makes the kernel ignore the initrd below.  The copy above
  // brought that zero with it, so stamp the field afterwards.
  //
  PublishTypeOfLoader (BootParams);

  *(UINT32 *)(BootParams + BP_CMD_LINE_PTR)  = (UINT32)CmdLinePhys;
  *(UINT32 *)(BootParams + BP_RAMDISK_IMAGE) = (UINT32)(UINTN)mInitrd;
  *(UINT32 *)(BootParams + BP_RAMDISK_SIZE)  = (UINT32)mInitrdSize;
  *(UINT32 *)(BootParams + BP_CODE32_START)  = Code32;

  //
  // pref_address (setup header 0x258) is the decompression output address and
  // is left at the image's CONFIG_PHYSICAL_START value; code32_start points at
  // the separate compressed-image copy placed above.
  //

  ZeroMem ((VOID *)(UINTN)CmdLinePhys, 4096);
  AsciiStrCpyS ((CHAR8 *)(UINTN)CmdLinePhys, 1024, mCmdLine);

  CopyMem ((VOID *)(UINTN)KernelPhys, Image + SetupBytes, KernelBytes);

  Serial ("[SELFTEST] bzImage: booting via the 32-bit boot protocol\r\n");
  //
  // Fill the kernel's e820 from the firmware map before we leave boot services:
  // this must happen while GetMemoryMap is still callable, and the map key it
  // returns is the same one ExitBootServices needs.
  //
  {
    UINT64  Rsdp = FindRsdp ();
    if (Rsdp != 0) {
      *(UINT64 *)(BootParams + 0x70) = Rsdp;
      //
      // boot_params.acpi_rsdp_addr (0x70) is ignored by this kernel, but the
      // documented acpi_rsdp= parameter works, so hand it over that way too.
      // Note the kernel reports ACPI enabled and both CPUs coming up only when
      // this parameter is present.
      //
      {
        CHAR8  NewCmd[512];
        UINTN  Len;
        UINTN  d;
        UINT64 RsdpVal = Rsdp;

        AsciiStrCpyS (NewCmd, sizeof (NewCmd), mCmdLine);
        Len = AsciiStrLen (NewCmd);
        AsciiStrCpyS (NewCmd + Len, sizeof (NewCmd) - Len, " acpi_rsdp=0x");
        Len += 12;
        for (d = 0; d < 16; d++) {
          UINTN  Nib = (UINTN)((RsdpVal >> (60 - 4 * d)) & 0xF);
          NewCmd[Len + d] = (CHAR8)(Nib < 10 ? ('0' + Nib) : ('a' + Nib - 10));
        }
        NewCmd[Len + 16] = 0;
        AsciiStrCpyS ((CHAR8 *)(UINTN)0x20000, 1024, NewCmd);
        Serial ("[SELFTEST] cmdline -> ");
        Serial (NewCmd);
        Serial ("\r\n");
      }
      Serial ("[SELFTEST] acpi rsdp -> ");
      SerialHex (Rsdp);
      Serial ("\r\n");
    } else {
      Serial ("[SELFTEST] acpi rsdp not found - the kernel will run without ACPI\r\n");
    }
  }

  BuildE820 (BootParams);

  ExitBootServicesNow ();

  //
  // Install our 32-bit segments, then let MdePkg's proven transition do the
  // long-mode -> protected-mode switch: it copies its stub below 4 GB, clears
  // CR0.PG, EFER.LME and CR4.PAE in the documented order, and transfers with
  // Context1 in ESI - which is where the boot protocol wants boot_params.
  //
  //
  // Entry path.  The 32-bit boot protocol requires CR0.PG=0, which is not a
  // legal guest state under VT-x without Unrestricted Guest:
  // IA32_VMX_CR0_FIXED0 contains PG, so VM entry rejects a guest with paging
  // off.  Penryn has no Unrestricted Guest, so we use the kernel's 64-bit
  // entry point instead (setup header xloadflags bit 1, XLF_KERNEL_64).
  // That path runs with paging enabled - a legal guest state - and the
  // firmware's identity map already covers the kernel.
  //
  {
    UINT16  XloadFlags = *(UINT16 *)(UINTN)(Image + 0x236);

    if ((XloadFlags & BIT1) == 0) {
      Serial ("[SELFTEST] bzImage: no XLF_KERNEL_64 - the 32-bit protocol "
              "cannot run under VT-x without unrestricted guest\r\n");
      CpuDeadLoop ();
    }
    Serial ("[SELFTEST] bzImage: entering the 64-bit entry point "
            "(paging stays on)\r\n");
  }

  AsmJumpKernel64 ((UINT32)(KernelPhys + 0x200), (UINT32)BootParamsPhys,
                   (UINT32)(StackPhys + 0x1000 - 16));

  return TRUE;
}

STATIC
VOID
EFIAPI
BootKernelNow (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_STATUS                    Status;
  EFI_HANDLE                    ImageHandle = NULL;
  UINTN                         ExitSize = 0;
  CHAR16                        *ExitData = NULL;
  EFI_LOADED_IMAGE_PROTOCOL     *Loaded;
  // (command line lives at file scope: mCmdLine)

  Serial ("[SELFTEST] ReadyToBoot: booting the injected kernel\r\n");

  //
  // The CI guest kernel is a bzImage built with CONFIG_EFI_STUB, i.e. a
  // PE/COFF image whose "MZ" header makes it loadable by the firmware.  Load
  // it through the EFI stub (the path the local Lifeboat rigs proved): the
  // stub owns the image allocation, publishes the initrd through the
  // LINUX_EFI_INITRD_MEDIA_GUID LoadFile2 protocol and hands ACPI over
  // natively.  The 32/64-bit boot protocol's boot_params/e820/low-page path
  // is only used for a bzImage that is not an EFI-stub PE.
  //
  if (IsBzImage (mKernel, (UINT32)mKernelSize) &&
      !((mKernel[0] == 'M') && (mKernel[1] == 'Z'))) {
    if (BootBzImage (mKernel, (UINT32)mKernelSize)) {
      return;
    }
  }

  //
  // The CI guest image is a raw vmlinux (ELF64): load its PT_LOAD segments and
  // enter the kernel's own startup_64 with paging on.  That is the path the
  // local rigs proved and it does not go through the bzImage decompressor,
  // whose CR3/EFER changes triple-fault under this VMX guest model.
  //
  if (IsElf64 (mKernel, (UINT32)mKernelSize)) {
    Serial ("[SELFTEST] payload is an ELF64 vmlinux\r\n");
    if (BootVmlinux (mKernel, (UINT32)mKernelSize)) {
      return;
    }
  }

  Status = gBS->LoadImage (
                  FALSE,
                  gImageHandle,
                  NULL,
                  (VOID *)mKernel,
                  mKernelSize,
                  &ImageHandle
                  );
  Serial ("[SELFTEST] kernel LoadImage -> ");
  SerialHex ((UINT64)Status);
  Serial ("\r\n");
  if (EFI_ERROR (Status)) {
    return;
  }

  //
  // Hand the kernel its command line.  The EFI stub reads LoadOptions when
  // LoadOptionsSize is non-zero; LoadOptions is CHAR16* (UCS-2), NOT the ASCII
  // string the boot protocol's cmd_line_ptr takes, so convert it here.  Passing
  // the CHAR8 buffer made the stub decode pairs of ASCII bytes and the kernel
  // came up without its console/earlyprintk options (the Clover path, where
  // the low-page allocation below fails and the bzImage boots through the
  // stub).
  //
  if (!EFI_ERROR (gBS->HandleProtocol (
                         ImageHandle,
                         &gEfiLoadedImageProtocolGuid,
                         (VOID **)&Loaded
                         )))
  {
    AsciiToUcs2 (mCmdLineUcs2, mCmdLine, ARRAY_SIZE (mCmdLineUcs2));
    Loaded->LoadOptions     = mCmdLineUcs2;
    Loaded->LoadOptionsSize = (UINT32)((AsciiStrLen (mCmdLine) + 1) * sizeof (CHAR16));
    Serial ("[SELFTEST] kernel LoadOptions (UCS-2, ");
    SerialHex ((UINT64)Loaded->LoadOptionsSize);
    Serial (" B) -> ");
    Serial (mCmdLine);
    Serial ("\r\n");
  }

  InstallInitrd ();

  Serial ("[SELFTEST] kernel StartImage (does not return if the kernel boots)\r\n");
  Status = gBS->StartImage (ImageHandle, &ExitSize, &ExitData);
  Serial ("[SELFTEST] kernel returned -> ");
  SerialHex ((UINT64)Status);
  Serial ("\r\n");
}

/**
  Parse the container and load the hypervisor driver from it.
  Returns the driver image size (0 if there is none).
**/
STATIC
UINT32
LoadHypervisor (
  IN  UINT8   *Payload,
  IN  UINT32   PayloadSize,
  OUT UINT8  **DriverImage
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  Handle = NULL;
  UINTN       ExitSize = 0;
  CHAR16      *ExitData = NULL;
  UINT8       *HvBase = NULL;
  UINT32      HvSize = 0;
  UINT32      KernelSize = 0;
  UINT32      InitrdSize = 0;

  *DriverImage = NULL;

  if (*(UINT32 *)Payload == CONTAINER_MAGIC) {
    HvSize     = *(UINT32 *)(Payload + 4);
    KernelSize = *(UINT32 *)(Payload + 8);
    InitrdSize = *(UINT32 *)(Payload + 12);
    HvBase     = Payload + 16;
    Serial ("[SELFTEST] container: hv=");
    SerialHex (HvSize);
    Serial (" kernel=");
    SerialHex (KernelSize);
    Serial (" initrd=");
    SerialHex (InitrdSize);
    Serial ("\r\n");

    if (KernelSize != 0) {
      mKernel     = HvBase + HvSize;
      mKernelSize = KernelSize;
      mInitrd     = mKernel + KernelSize;
      mInitrdSize = InitrdSize;
    }
  } else {
    //
    // Legacy single-image payload: the whole thing is the driver.  (This used
    // to return without loading anything, so a driver-only run silently did
    // nothing at all.)
    //
    HvSize = PayloadSize;
    HvBase = Payload;
    Serial ("[SELFTEST] single image: driver=");
    SerialHex (HvSize);
    Serial ("\r\n");
  }

  if (HvSize != 0) {
    *DriverImage = HvBase;
    Status = gBS->LoadImage (FALSE, gImageHandle, NULL, HvBase, HvSize, &Handle);
    Serial ("[SELFTEST] driver LoadImage -> ");
    SerialHex ((UINT64)Status);
    Serial ("\r\n");
    if (!EFI_ERROR (Status)) {
      Status = gBS->StartImage (Handle, &ExitSize, &ExitData);
      Serial ("[SELFTEST] driver StartImage -> ");
      SerialHex ((UINT64)Status);
      Serial ("\r\n");
    }
  }

  //
  // Scheduling the kernel is independent of whether a driver was present: with
  // hv_size == 0 this is the baseline run (kernel with no hypervisor), which is
  // how we tell a guest/rig fault from a hypervisor fault.
  //
  if (mKernelSize != 0) {
    EFI_EVENT  Event = NULL;

    if (!EFI_ERROR (gBS->CreateEventEx (
                           EVT_NOTIFY_SIGNAL,
                           TPL_CALLBACK,
                           BootKernel,
                           NULL,
                           &gEfiEventReadyToBootGuid,
                           &Event
                           )))
    {
      Serial ("[SELFTEST] kernel boot scheduled at ReadyToBoot\r\n");

      //
      // Legacy-BIOS boot managers (CloverEFI boot7) never signal
      // gEfiEventReadyToBootGuid, so the kernel would never start.  Arm a
      // one-shot fallback timer as well: a real UEFI BDS always reaches
      // ReadyToBoot long before this expires (and starting the kernel leaves
      // boot services, after which no timer can fire), so the fallback only
      // ever runs on a BIOS-resident loader.
      //
      {
        EFI_EVENT  Fallback = NULL;

        if (!EFI_ERROR (gBS->CreateEvent (
                               EVT_TIMER | EVT_NOTIFY_SIGNAL,
                               TPL_CALLBACK,
                               BootKernel,
                               NULL,
                               &Fallback
                               )))
        {
          //
          // Remember it so BootKernel - whichever event starts the boot - can
          // cancel it and keep a failed attempt from being repeated.
          //
          mKernelBootFallback = Fallback;
          gBS->SetTimer (Fallback, TimerRelative, 5 * 10000000ull);   // 5 s
          Serial ("[SELFTEST] kernel boot fallback timer armed (5 s, no "
                  "ReadyToBoot)\r\n");
        }
      }
    }
  }
  return HvSize;
}

EFI_STATUS
EFIAPI
SelfTestEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  UINT8       *Buffer;
  UINT64      Physical;
  UINT8       Status3;
  UINTN       Wait;
  UINTN       Index;
  UINT32      *Header;
  UINT8       *Payload;
  UINT32      PayloadSize;

  SerialInit ();
  Serial ("\r\n[SELFTEST] entry\r\n");

  //
  // Unit-test the ELF entry translation at every boot.  This is the invariant
  // the 2026-12-07 CI triple fault violated: a physical e_entry
  // (0x10000000) must reach the CPU unchanged, not be turned into a
  // kernel-map offset (0x90000000).
  //
  (VOID)ElfEntrySelfTest ();

  //
  // The container is tens of megabytes (kernel + initrd), and the emulator
  // writes it at the buffer's physical address - so the buffer must sit well
  // below the top of RAM or the injection would run off the end.  Ask for a
  // fixed low address first, then fall back.
  //
  Buffer = NULL;
  {
    EFI_PHYSICAL_ADDRESS  Addr;
    UINTN                 Pages = EFI_SIZE_TO_PAGES (LOADER_BUFFER_SIZE);
    UINTN                 Candidates[2] = { 0x20000000ULL, 0x10000000ULL };
    UINTN                 c;

    for (c = 0; c < 2; c++) {
      Addr = (EFI_PHYSICAL_ADDRESS)Candidates[c];
      //
      // EfiReservedMemoryType, not EfiBootServicesData: this buffer holds the
      // kernel AND the initrd that the kernel is told to use through the
      // LoadFile2 protocol.  Boot-services pages become free the moment the
      // guest calls ExitBootServices, so the guest would be free to overwrite
      // its own initrd while decompressing - exactly the kind of thing that
      // ends in a triple fault with no message.
      //
      if (!EFI_ERROR (gBS->AllocatePages (AllocateAddress, EfiReservedMemoryType, Pages, &Addr))) {
        Buffer = (UINT8 *)(UINTN)Addr;
        break;
      }
    }
  }
  if (Buffer == NULL) {
    Buffer = AllocatePool (LOADER_BUFFER_SIZE);
  }
  if (Buffer == NULL) {
    Serial ("[SELFTEST] out of memory\r\n");
    return EFI_OUT_OF_RESOURCES;
  }

  Physical = (UINT64)(UINTN)Buffer;
  Serial ("[SELFTEST] buffer -> ");
  SerialHex (Physical);
  Serial ("\r\n");

  for (Index = 0; Index < 8; Index++) {
    IoWrite8 ((UINT16)(0x4F0 + Index), (UINT8)(Physical >> (Index * 8)));
  }
  IoWrite8 (0x4F8, 1);

  Status3 = 0;
  for (Wait = 0; Wait < 3000; Wait++) {
    Status3 = IoRead8 (0x4F9);
    if (Status3 != 0) {
      break;
    }
    gBS->Stall (1000);
  }

  Header      = (UINT32 *)Buffer;
  Payload     = Buffer + 8;          /* after the emulator's 8-byte header */
  PayloadSize = Header[1];

  Serial ("[SELFTEST] load status -> ");
  SerialHex ((UINT64)Status3);
  Serial ("  magic -> ");
  SerialHex ((UINT64)Header[0]);
  Serial ("  size -> ");
  SerialHex ((UINT64)PayloadSize);
  Serial ("\r\n");

  if (Status3 != 1) {
    Serial ("[SELFTEST] emulator did not provide an image (set BX_LOADFILE)\r\n");
    return EFI_NOT_FOUND;
  }

  LoadHypervisor (Payload, PayloadSize, (UINT8 **)&Buffer);

  Serial ("[SELFTEST] done\r\n");
  (VOID)Status;
  return EFI_SUCCESS;
}
