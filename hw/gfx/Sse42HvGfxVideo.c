/** @file
  Graphics-mode discovery shared by the DXE driver's panic screen and the boot
  manager's splash/support page: the GOP mode, the legacy VBE INT 10h thunk,
  mode parsing/validation, current-mode selection and (for the boot manager)
  picking/entering/leaving a graphics mode.

  The code that used to live in Sse42HvGfxPanic.c is here unchanged so there is
  one implementation of the hard parts: AsmPrepareThunk16/AsmThunk16 setup below
  1 MiB, the IVT validity gate that keeps a UEFI-only machine out of real mode,
  and the VBE 4F00-family parsing.  Sse42HvGfxPanic.c keeps only the panic
  screen itself.

  The module does not touch PCDs: the driver passes FeaturePcdGet
  (PcdSse42HvPanicGfx) as Enable and keeps its exact gating; the boot manager
  passes TRUE for its own splash.

  Licence: BSD-2-Clause-Patent (shared with the BSD boot manager; see
  Sse42HvGfxDraw.h).

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/SynchronizationLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include <Protocol/GraphicsOutput.h>

#include "Sse42HvGfxVideo.h"

//
// The reserved pages below 1 MiB.  The layout must start AFTER the thunk code
// that AsmPrepareThunk16 copies into RealModeBuffer: m16Size is not a small
// constant (it includes the 64-bit transition stub and the GDT), so the old
// fixed 0x300 offset was overwritten by the copy.  Offsets from the page base:
//
//   0x0000                   RealModeBuffer (AsmPrepareThunk16 writes m16Size)
//   ALIGN(m16Size, 16)      IA32_REGISTER_SET handed to AsmThunk16
//   +0x0800                 real-mode stack top (2 KiB, grows down)
//   +0x0900                 16-bit stub: int 10h ; retf
//   +0x0A00                 VBE mode-info buffer (512 bytes)
//
// The sub-1-MiB window on the legacy-BIOS/boot-menu path holds exactly THREE
// free conventional pages (measured: 0x86000..0x89000).  The S3 wake page needs
// one of them and the INT 10h thunk needs this many, so the two together must
// fit in three.  The thunk only consumes ALIGN(m16Size,16)+0xC00 bytes; with
// m16Size = 0x130 (measured from the built Thunk16.obj) that is 0xD30 bytes, so
// TWO pages carry it with room to spare.  Three would leave zero for the wake
// page and S3 stayed REFUSED ("no free page below 1 MiB"); two leaves one.
//
#define SSE42HV_GFX_THUNK_PAGES      2u
#define SSE42HV_GFX_PAGE_SIZE        0x1000u
#define SSE42HV_GFX_VBE_BUFFER_SIZE  512u

#define SSE42HV_GFX_MIN_WIDTH        320u
#define SSE42HV_GFX_MAX_WIDTH        8192u
#define SSE42HV_GFX_MIN_HEIGHT       200u
#define SSE42HV_GFX_MAX_HEIGHT       8192u
#define SSE42HV_GFX_MAX_STRIDE       16384u
#define SSE42HV_GFX_MIN_LFB          0x100000u

#define SSE42HV_VBE_MODE_ATTR_SUPPORTED   0x0001u
#define SSE42HV_VBE_MODE_ATTR_GRAPHICS    0x0010u
#define SSE42HV_VBE_MODE_ATTR_LINEAR      0x0080u
#define SSE42HV_VBE_MEMORY_MODEL_PACKED   4u
#define SSE42HV_VBE_MEMORY_MODEL_DIRECT   6u

#ifndef SSE42HV_DEBUG_CHECKS
#define SSE42HV_DEBUG_CHECKS  0
#endif

//
// The boot manager caps its splash at 1024x768: the layout is designed for
// that mode, and a smaller capture window keeps the BX_VGA_GEOM constant in
// the CI/rig invocation honest.  The panic path is not affected by this cap.
// A test build may override them on the compiler command line to prove the
// same layout at 800x600 (see hw/release/README.md).
//
#ifndef SSE42HV_BOOTMENU_MAX_WIDTH
#define SSE42HV_BOOTMENU_MAX_WIDTH   1024u
#endif
#ifndef SSE42HV_BOOTMENU_MAX_HEIGHT
#define SSE42HV_BOOTMENU_MAX_HEIGHT  768u
#endif

#pragma pack(1)
typedef struct {
  UINT16  ModeAttributes;
  UINT8   WinAAttributes;
  UINT8   WinBAttributes;
  UINT16  WinGranularity;
  UINT16  WinSize;
  UINT16  WinASegment;
  UINT16  WinBSegment;
  UINT32  WinFuncPtr;
  UINT16  BytesPerScanLine;
  UINT16  XResolution;
  UINT16  YResolution;
  UINT8   XCharSize;
  UINT8   YCharSize;
  UINT8   NumberOfPlanes;
  UINT8   BitsPerPixel;
  UINT8   NumberOfBanks;
  UINT8   MemoryModel;
  UINT8   BankSize;
  UINT8   NumberOfImagePages;
  UINT8   Reserved1;
  UINT8   RedMaskSize;
  UINT8   RedFieldPosition;
  UINT8   GreenMaskSize;
  UINT8   GreenFieldPosition;
  UINT8   BlueMaskSize;
  UINT8   BlueFieldPosition;
  UINT8   RsvdMaskSize;
  UINT8   RsvdFieldPosition;
  UINT8   DirectColorModeInfo;
  UINT32  PhysBasePtr;
  UINT32  OffScreenMemOffset;
  UINT16  OffScreenMemSize;
  UINT8   Reserved2[206];
} SSE42HV_VBE_MODE_INFO;
#pragma pack()

STATIC BOOLEAN                mVideoEnabled;
STATIC BOOLEAN                mVideoInitDone;
STATIC BOOLEAN                mGopValid;
STATIC SSE42HV_GFX_MODE       mGopMode;
STATIC BOOLEAN                mEntryVbeValid;
STATIC SSE42HV_GFX_MODE       mEntryVbeMode;

STATIC EFI_PHYSICAL_ADDRESS   mThunkPage;
STATIC UINT32                 mVbePhys;
STATIC THUNK_CONTEXT          mThunkContext;
STATIC IA32_REGISTER_SET      *mThunkRegs;
STATIC UINT16                 mThunkCodeSeg;
STATIC UINT16                 mThunkCodeOff;
STATIC UINT16                 mThunkStackSeg;
STATIC UINT16                 mThunkStackOff;
STATIC UINT32                 mInt10Vector;
STATIC BOOLEAN                mThunkReady;
#if SSE42HV_DEBUG_CHECKS
STATIC BOOLEAN                mThunkFirstCallLogged;
STATIC BOOLEAN                mThunkFirstReturnLogged;
#endif
STATIC volatile UINT32        mGfxThunkBusy;

// ---------------------------------------------------------------------------
// 16-bit real-mode thunk (EDK2 BaseLib AsmThunk16)
// ---------------------------------------------------------------------------

STATIC
UINT32
GfxReadIvT10 (
  VOID
  )
{
  return *(volatile UINT32 *)(UINTN)(0x10 * 4);
}

//
// Issue one INT 10h through the thunk.  The stub is 'int 10h; retf'; the
// register block and the VBE buffer are in the reserved low page.
//
STATIC
BOOLEAN
GfxRealModeInt10 (
  IN  UINT16                Ax,
  IN  UINT16                Bx,
  IN  UINT16                Cx,
  IN  UINT16                Dx,
  IN  UINT32                Es,
  IN  UINT16                Di,
  OUT IA32_REGISTER_SET     *Out
  )
{
  UINT32  Vector;

  if (!mThunkReady || (mThunkRegs == NULL)) {
    return FALSE;
  }
  Vector = GfxReadIvT10 ();
  if ((Vector == 0) || (Vector != mInt10Vector)) {
    //
    // The IVT entry moved or vanished: the vector validated at entry is no
    // longer what an INT would dispatch through.  Do not call it.
    //
    return FALSE;
  }
  if ((mInt10Vector >> 16) < 0xA000) {
    return FALSE;
  }
  if (InterlockedCompareExchange32 (&mGfxThunkBusy, 0, 1) != 0) {
    return FALSE;                 // another CPU is already using the thunk
  }

  ZeroMem (mThunkRegs, sizeof (*mThunkRegs));
  mThunkRegs->E.EAX    = Ax;
  mThunkRegs->E.EBX    = Bx;
  mThunkRegs->E.ECX    = Cx;
  mThunkRegs->E.EDX    = Dx;
  mThunkRegs->E.ESI    = 0;
  mThunkRegs->E.EDI    = Di;
  mThunkRegs->E.EBP    = 0;
  mThunkRegs->E.ESP    = mThunkStackOff;
  mThunkRegs->E.DS     = 0;
  mThunkRegs->E.ES     = (UINT16)Es;
  mThunkRegs->E.FS     = 0;
  mThunkRegs->E.GS     = 0;
  mThunkRegs->E.EFLAGS.UintN = 0;          // IF=0 across the real-mode call
  mThunkRegs->E.Eip    = mThunkCodeOff;
  mThunkRegs->E.CS     = mThunkCodeSeg;
  mThunkRegs->E.SS     = mThunkStackSeg;
  MemoryFence ();

#if SSE42HV_DEBUG_CHECKS
  if (!mThunkFirstCallLogged) {
    mThunkFirstCallLogged = TRUE;
    DEBUG ((
      DEBUG_ERROR,
      "[Gfx] thunk call: ax=%x cs:eip=%04x:%04x ss:esp=%04x:%04x\n",
      Ax, mThunkCodeSeg, mThunkCodeOff, mThunkStackSeg, (UINT16)mThunkRegs->E.ESP
      ));
  }
#endif

  AsmThunk16 (&mThunkContext);

#if SSE42HV_DEBUG_CHECKS
  if (!mThunkFirstReturnLogged) {
    mThunkFirstReturnLogged = TRUE;
    DEBUG ((
      DEBUG_ERROR,
      "[Gfx] thunk return: eax=%x ebx=%x ecx=%x edx=%x cs:eip=%04x:%04x ss:esp=%04x:%04x\n",
      mThunkRegs->E.EAX, mThunkRegs->E.EBX, mThunkRegs->E.ECX, mThunkRegs->E.EDX,
      mThunkRegs->E.CS, mThunkRegs->E.Eip, mThunkRegs->E.SS, (UINT16)mThunkRegs->E.ESP
      ));
  }
#endif

  if (Out != NULL) {
    CopyMem (Out, mThunkRegs, sizeof (*Out));
  }
  InterlockedCompareExchange32 (&mGfxThunkBusy, 1, 0);
  return TRUE;
}

STATIC
UINT16
GfxGetVbeCurrentMode (
  VOID
  )
{
  IA32_REGISTER_SET  Regs;

  ZeroMem (&Regs, sizeof (Regs));
  if (!GfxRealModeInt10 (0x4F03, 0, 0, 0, 0, 0, &Regs)) {
    DEBUG ((DEBUG_ERROR, "[Gfx] VBE 4F03 thunk call failed\n"));
    return 0xFFFF;
  }
  if ((Regs.E.EAX & 0xFFFF) != 0x004F) {
    DEBUG ((
      DEBUG_ERROR,
      "[Gfx] VBE 4F03 refused: AX=0x%x (BDA[0x449] mode byte=0x%x)\n",
      (UINT32)(Regs.E.EAX & 0xFFFF),
      (UINT32)*(volatile UINT8 *)(UINTN)0x449
      ));
    return 0xFFFF;
  }
  DEBUG ((DEBUG_ERROR, "[Gfx] VBE 4F03: current mode=0x%x\n",
          (UINT32)(Regs.E.EBX & 0xFFFF)));
  return (UINT16)(Regs.E.EBX & 0xFFFF);
}

STATIC
BOOLEAN
GfxGetVbeModeInfo (
  IN  UINT16                  Mode,
  OUT SSE42HV_VBE_MODE_INFO  *Info
  )
{
  IA32_REGISTER_SET  Regs;
  UINT32             Phys;
  UINT32             Es;

  if (Info == NULL) {
    return FALSE;
  }
  Phys = mVbePhys;
  Es   = Phys >> 4;
  ZeroMem (Info, sizeof (*Info));
  ZeroMem (&Regs, sizeof (Regs));
  if (!GfxRealModeInt10 (0x4F01, 0, Mode, 0, Es, (UINT16)(Phys & 0xF), &Regs)) {
    return FALSE;
  }
  if ((Regs.E.EAX & 0xFFFF) != 0x004F) {
#if SSE42HV_DEBUG_CHECKS
    DEBUG ((DEBUG_ERROR, "[Gfx] VBE 4F01 mode 0x%x refused: AX=0x%x\n",
            (UINT32)Mode, (UINT32)(Regs.E.EAX & 0xFFFF)));
#endif
    return FALSE;
  }
  CopyMem (Info, (VOID *)(UINTN)Phys, sizeof (*Info));
  return TRUE;
}

STATIC
BOOLEAN
GfxVbeModeToMode (
  IN  CONST SSE42HV_VBE_MODE_INFO  *Info,
  IN  UINT16                        ModeNumber,
  OUT SSE42HV_GFX_MODE             *Mode
  )
{
  UINT32  Bpp;
  UINT32  StrideBytes;
  UINT32  BytesPerPixel;

  ZeroMem (Mode, sizeof (*Mode));
  if ((Info->ModeAttributes & SSE42HV_VBE_MODE_ATTR_SUPPORTED) == 0) {
    return FALSE;
  }
  if ((Info->ModeAttributes & SSE42HV_VBE_MODE_ATTR_GRAPHICS) == 0) {
    return FALSE;
  }
  if ((Info->ModeAttributes & SSE42HV_VBE_MODE_ATTR_LINEAR) == 0) {
    return FALSE;
  }
  if ((Info->MemoryModel != SSE42HV_VBE_MEMORY_MODEL_PACKED) &&
      (Info->MemoryModel != SSE42HV_VBE_MEMORY_MODEL_DIRECT)) {
    return FALSE;
  }
  if (Info->NumberOfPlanes != 1) {
    return FALSE;
  }
  Bpp = Info->BitsPerPixel;
  if ((Bpp != 16) && (Bpp != 24) && (Bpp != 32)) {
    return FALSE;
  }
  if (Info->PhysBasePtr == 0) {
    return FALSE;
  }
  BytesPerPixel = Bpp / 8;
  StrideBytes   = Info->BytesPerScanLine;
  if ((StrideBytes == 0) || ((StrideBytes % BytesPerPixel) != 0)) {
    return FALSE;
  }

  Mode->Base          = (UINT64)Info->PhysBasePtr;
  Mode->Size          = 0;
  Mode->Width         = Info->XResolution;
  Mode->Height        = Info->YResolution;
  Mode->Stride        = StrideBytes / BytesPerPixel;
  Mode->BytesPerPixel = BytesPerPixel;
  Mode->Source        = SSE42HV_GFX_SRC_VBE;
  Mode->VbeMode       = ModeNumber;

  if (Bpp == 24) {
    //
    // VBE direct-colour 24bpp is the one layout with no room for masks in our
    // descriptor: the bytes must be B,G,R (red field at bit 16).
    //
    if ((Info->RedMaskSize != 8) || (Info->RedFieldPosition != 16) ||
        (Info->GreenMaskSize != 8) || (Info->GreenFieldPosition != 8) ||
        (Info->BlueMaskSize != 8) || (Info->BlueFieldPosition != 0)) {
      return FALSE;
    }
    Mode->Format = SSE42HV_GFX_FMT_BGR24;
  } else if ((Bpp == 16) || (Bpp == 32)) {
    if ((Info->RedMaskSize == 0) || (Info->GreenMaskSize == 0) ||
        (Info->BlueMaskSize == 0)) {
      return FALSE;
    }
    Mode->Format = (Bpp == 16) ? SSE42HV_GFX_FMT_MASK16 : SSE42HV_GFX_FMT_MASK32;
    Sse42HvGfxSetMask (&Mode->RedMask, Info->RedMaskSize, Info->RedFieldPosition);
    Sse42HvGfxSetMask (&Mode->GreenMask, Info->GreenMaskSize, Info->GreenFieldPosition);
    Sse42HvGfxSetMask (&Mode->BlueMask, Info->BlueMaskSize, Info->BlueFieldPosition);
  } else {
    return FALSE;
  }

  return Sse42HvGfxModeValidate (Mode);
}

STATIC
BOOLEAN
GfxSelectVbeCurrentMode (
  OUT SSE42HV_GFX_MODE  *Mode
  )
{
  UINT16                 VbeMode;
  SSE42HV_VBE_MODE_INFO  Info;

  VbeMode = GfxGetVbeCurrentMode ();
  if ((VbeMode == 0xFFFF) || (VbeMode < 0x0100)) {
    //
    // 0xFFFF means the BIOS refused.  A mode below 0x100 is a VGA text/planar
    // mode the linear blitter cannot describe; do not guess.
    //
    return FALSE;
  }
  if (!GfxGetVbeModeInfo (VbeMode, &Info)) {
    return FALSE;
  }
  return GfxVbeModeToMode (&Info, VbeMode, Mode);
}

// ---------------------------------------------------------------------------
// GOP mode cache
// ---------------------------------------------------------------------------

STATIC
UINT32
GfxMaskWidth (
  IN UINT32  Mask
  )
{
  UINT32  Width;
  UINT32  Bit;

  Width = 0;
  for (Bit = 0; Bit < 32; Bit++) {
    if ((Mask & (1u << Bit)) != 0) {
      Width = Bit + 1;
    }
  }
  return Width;
}

STATIC
UINT32
GfxMaskShift (
  IN UINT32  Mask
  )
{
  UINT32  Shift;

  Shift = 0;
  while ((Shift < 32) && ((Mask & (1u << Shift)) == 0)) {
    Shift++;
  }
  return Shift;
}

STATIC
BOOLEAN
GfxModeFromGop (
  OUT SSE42HV_GFX_MODE                         *Mode,
  IN  EFI_PHYSICAL_ADDRESS                     Base,
  IN  UINTN                                    Size,
  IN  CONST EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  *Info
  )
{
  UINT32  MaxBit;
  UINT32  RedBit;
  UINT32  GreenBit;
  UINT32  BlueBit;
  UINT32  Bpp;

  ZeroMem (Mode, sizeof (*Mode));
  if (Info == NULL) {
    return FALSE;
  }
  Mode->Base   = (UINT64)Base;
  Mode->Size   = (UINT64)Size;
  Mode->Width  = Info->HorizontalResolution;
  Mode->Height = Info->VerticalResolution;
  Mode->Stride = Info->PixelsPerScanLine;
  Mode->Source = SSE42HV_GFX_SRC_GOP;

  switch (Info->PixelFormat) {
    case PixelBlueGreenRedReserved8BitPerColor:
      Mode->BytesPerPixel = 4;
      Mode->Format        = SSE42HV_GFX_FMT_BGRX32;
      break;
    case PixelRedGreenBlueReserved8BitPerColor:
      Mode->BytesPerPixel = 4;
      Mode->Format        = SSE42HV_GFX_FMT_RGBX32;
      break;
    case PixelBitMask:
      RedBit   = GfxMaskWidth (Info->PixelInformation.RedMask);
      GreenBit = GfxMaskWidth (Info->PixelInformation.GreenMask);
      BlueBit  = GfxMaskWidth (Info->PixelInformation.BlueMask);
      MaxBit   = RedBit;
      if (GreenBit > MaxBit) {
        MaxBit = GreenBit;
      }
      if (BlueBit > MaxBit) {
        MaxBit = BlueBit;
      }
      Bpp = (MaxBit + 7) / 8;
      if ((Bpp != 2) && (Bpp != 4)) {
        return FALSE;
      }
      Mode->BytesPerPixel = Bpp;
      Mode->Format        = (Bpp == 2) ? SSE42HV_GFX_FMT_MASK16 : SSE42HV_GFX_FMT_MASK32;
      Sse42HvGfxSetMask (&Mode->RedMask, (UINT8)RedBit,
                         (UINT8)GfxMaskShift (Info->PixelInformation.RedMask));
      Sse42HvGfxSetMask (&Mode->GreenMask, (UINT8)GreenBit,
                         (UINT8)GfxMaskShift (Info->PixelInformation.GreenMask));
      Sse42HvGfxSetMask (&Mode->BlueMask, (UINT8)BlueBit,
                         (UINT8)GfxMaskShift (Info->PixelInformation.BlueMask));
      break;
    default:
      return FALSE;
  }

  return Sse42HvGfxModeValidate (Mode);
}

STATIC
VOID
GfxCacheGopMode (
  VOID
  )
{
  EFI_GRAPHICS_OUTPUT_PROTOCOL         *Gop;
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  Info;

  mGopValid = FALSE;
  if ((gBS == NULL) || (gBS->LocateProtocol == NULL)) {
    return;
  }
  Gop = NULL;
  if (EFI_ERROR (gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&Gop))) {
    DEBUG ((DEBUG_ERROR, "[Gfx] no GOP protocol installed at this point\n"));
    return;
  }
  if ((Gop == NULL) || (Gop->Mode == NULL) || (Gop->Mode->Info == NULL)) {
    DEBUG ((DEBUG_ERROR, "[Gfx] GOP protocol has no current mode\n"));
    return;
  }
  CopyMem (&Info, Gop->Mode->Info, sizeof (Info));
  if (GfxModeFromGop (&mGopMode, Gop->Mode->FrameBufferBase,
                      (UINTN)Gop->Mode->FrameBufferSize, &Info)) {
    mGopValid = TRUE;
    DEBUG ((
      DEBUG_ERROR,
      "[Gfx] GOP mode cached: %ux%u stride=%u fmt=%u base=0x%lx size=0x%lx\n",
      mGopMode.Width, mGopMode.Height, mGopMode.Stride, mGopMode.Format,
      mGopMode.Base, mGopMode.Size
      ));
  } else {
    DEBUG ((
      DEBUG_ERROR,
      "[Gfx] GOP mode rejected: %ux%u stride=%u pixelformat=%u base=0x%lx size=0x%lx\n",
      Info.HorizontalResolution, Info.VerticalResolution, Info.PixelsPerScanLine,
      Info.PixelFormat, (UINT64)Gop->Mode->FrameBufferBase,
      (UINT64)Gop->Mode->FrameBufferSize
      ));
  }
}

// ---------------------------------------------------------------------------
// Thunk setup
// ---------------------------------------------------------------------------

STATIC
BOOLEAN
GfxLegacyBiosLooksPresent (
  VOID
  )
{
  UINT32  Int10;
  UINT32  Int08;
  UINT16  BaseMemKb;
  UINT32  RomBase;
  UINT16  RomSignature;
  UINT8   FirstByte;

  Int10 = GfxReadIvT10 ();
  if ((Int10 == 0) || ((Int10 >> 16) < 0xA000)) {
    return FALSE;
  }
  //
  // A real-mode BIOS populates the timer vector and the base-memory word in
  // the BIOS data area as well; a UEFI-only firmware (OVMF) leaves them zero
  // even if the reset-vector area happens to contain something.  This is the
  // gate that keeps the panic path from entering real mode on a machine with
  // no BIOS to return from.
  //
  Int08 = *(volatile UINT32 *)(UINTN)(0x08 * 4);
  if ((Int08 == 0) || ((Int08 >> 16) < 0xA000)) {
    return FALSE;
  }
  BaseMemKb = *(volatile UINT16 *)(UINTN)0x413;
  if ((BaseMemKb < 512) || (BaseMemKb > 4096)) {
    return FALSE;
  }
  //
  // The vector must land in a ROM window whose start carries the option-ROM /
  // system-BIOS signature, and must not point at blank memory.
  //
  RomBase = (UINT32)((Int10 >> 16) << 4);
  if (RomBase < 0xA0000) {
    return FALSE;
  }
  RomSignature = *(volatile UINT16 *)(UINTN)RomBase;
  if ((RomSignature != 0xAA55) && ((Int10 >> 16) != 0xF000)) {
    return FALSE;
  }
  FirstByte = *(volatile UINT8 *)(UINTN)((RomBase + (Int10 & 0xFFFF)) & 0xFFFFF);
  if ((FirstByte == 0x00) || (FirstByte == 0xFF)) {
    return FALSE;
  }
  mInt10Vector = Int10;
  DEBUG ((DEBUG_ERROR,
          "[Gfx] legacy BIOS present: IVT[0x10]=0x%x IVT[0x08]=0x%x base_mem=%u KiB\n",
          Int10, Int08, BaseMemKb));
  return TRUE;
}

STATIC
BOOLEAN
GfxPrepareThunk (
  IN EFI_PHYSICAL_ADDRESS  MaxLowAddress
  )
{
  EFI_PHYSICAL_ADDRESS  Addr;
  UINT32                BufferSize;
  UINT32                StackSize;
  UINT8                 *Page;

  //
  // Only enter real mode if the machine still looks like it has a legacy BIOS.
  // A UEFI-only machine (OVMF) has no real-mode IVT and fails here cleanly,
  // before anything is allocated and before any 16-bit code is entered.
  //
  if (!GfxLegacyBiosLooksPresent ()) {
    DEBUG ((DEBUG_ERROR,
            "[Gfx] no legacy BIOS environment (IVT[0x10]=0x%x, BDA[0x413]=%u) - "
            "VBE disabled\n",
            GfxReadIvT10 (), *(volatile UINT16 *)(UINTN)0x413));
    return FALSE;
  }

  AsmGetThunk16Properties (&BufferSize, &StackSize);
  if ((Sse42HvGfxAlignUp (BufferSize, 16) + 0xA00 + SSE42HV_GFX_VBE_BUFFER_SIZE) >
      (SSE42HV_GFX_THUNK_PAGES * SSE42HV_GFX_PAGE_SIZE)) {
    DEBUG ((DEBUG_ERROR, "[Gfx] thunk needs %u+%u bytes - too large\n",
            BufferSize, StackSize));
    return FALSE;
  }

  //
  // The caller picks the ceiling.  The driver keeps its historical 0x80000
  // first choice so the panic path is bit-for-bit the behaviour its evidence
  // was taken with.  The boot manager runs AFTER the driver has already
  // reserved 0x80000, so it asks for a lower page (0x60000) and the two thunks
  // coexist without either falling through to the 0x9F000 last resort.
  //
  Addr = MaxLowAddress;
  if (EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType,
                                     SSE42HV_GFX_THUNK_PAGES, &Addr))) {
    Addr = 0x9F000;
    if (EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType,
                                       SSE42HV_GFX_THUNK_PAGES, &Addr))) {
      DEBUG ((DEBUG_ERROR, "[Gfx] no reserved page below 1 MiB for the INT 10h thunk\n"));
      return FALSE;
    }
  }
  mThunkPage = Addr;
  Page       = (UINT8 *)(UINTN)mThunkPage;
  ZeroMem (Page, SSE42HV_GFX_THUNK_PAGES * SSE42HV_GFX_PAGE_SIZE);

  //
  // The thunk copy owns [0, ALIGN(m16Size,16)); everything the BIOS call needs
  // lives after it.  This is the layout bug that hung the first attempt: the
  // old fixed 0x300 stub offset was inside the copied transition code.
  //
  {
    UINT32  Base;

    Base = Sse42HvGfxAlignUp (BufferSize, 16);
    if (Base + 0xA00 + SSE42HV_GFX_VBE_BUFFER_SIZE >
        SSE42HV_GFX_THUNK_PAGES * SSE42HV_GFX_PAGE_SIZE) {
      DEBUG ((DEBUG_ERROR, "[Gfx] thunk layout does not fit (%u bytes)\n", Base));
      return FALSE;
    }
    mVbePhys       = (UINT32)(mThunkPage + Base + 0xA00);
    mThunkRegs     = (IA32_REGISTER_SET *)(UINTN)(mThunkPage + Base);
    //
    // One 64 KiB real-mode segment based at the page: CS:IP and SS:SP are both
    // offsets into it.  Using the stack ADDRESS as the segment and its low
    // nibble as SP puts SP at 0 (or near it), so the first push wraps to
    // SS:FFFE and the stack grows away from the page instead of down through
    // it - the second bug that hung the thunk (and it would overwrite the
    // stub/VBE buffer while the BIOS was still running).
    //
    mThunkStackSeg = (UINT16)(mThunkPage >> 4);
    mThunkStackOff = (UINT16)((Base + 0x800) & 0xFFFF);
    mThunkCodeSeg  = (UINT16)(mThunkPage >> 4);
    mThunkCodeOff  = (UINT16)((Base + 0x900) & 0xFFFF);

    //
    // int 10h ; retf .  AsmThunk16 calls the entry with a 16-bit far call and
    // expects a retf, so the stub is exactly these three bytes.
    //
    Page[Base + 0x900] = 0xCD;
    Page[Base + 0x901] = 0x10;
    Page[Base + 0x902] = 0xCB;
  }

  ZeroMem (&mThunkContext, sizeof (mThunkContext));
  mThunkContext.RealModeState      = mThunkRegs;
  mThunkContext.RealModeBuffer     = (VOID *)(UINTN)mThunkPage;
  mThunkContext.RealModeBufferSize = SSE42HV_GFX_PAGE_SIZE;
  mThunkContext.ThunkAttributes    = 0;
  AsmPrepareThunk16 (&mThunkContext);
  mThunkReady = TRUE;

  DEBUG ((DEBUG_ERROR,
          "[Gfx] INT 10h thunk ready at 0x%lx (IVT[0x10]=0x%x, stub %04x:%04x)\n",
          (UINT64)mThunkPage, mInt10Vector, mThunkCodeSeg, mThunkCodeOff));
  return TRUE;
}

STATIC
VOID
GfxCacheEntryVbeMode (
  VOID
  )
{
  SSE42HV_VBE_MODE_INFO  Info;
  IA32_REGISTER_SET      Probe;
  UINT16                 Mode;

  //
  // Trivial real-mode call first (INT 10h AH=0F: get current video mode).  It
  // validates the thunk without depending on VBE; if this does not return, the
  // failure is in the transition, not in the VBE BIOS.
  //
  ZeroMem (&Probe, sizeof (Probe));
  if (!GfxRealModeInt10 (0x0F00, 0, 0, 0, 0, 0, &Probe)) {
    DEBUG ((DEBUG_ERROR, "[Gfx] INT 10h thunk call failed before the BIOS ran\n"));
    return;
  }
  DEBUG ((DEBUG_ERROR, "[Gfx] INT 10h AH=0F returned AL=0x%x (thunk works)\n",
          (UINT32)(Probe.E.EAX & 0xFF)));

  //
  // VBE presence probe: AX=4F00 with ES:DI pointing at the mode-info buffer.
  // A VBE BIOS answers AX=0x004F and writes "VESA" at the buffer's start; this
  // distinguishes "INT 10h works but the VGA BIOS has no VBE" from "the thunk
  // never reached the BIOS" (the 4F03 refusal alone cannot tell them apart).
  //
  {
    IA32_REGISTER_SET  Vbe;
    UINT8              *Raw;

    ZeroMem (&Vbe, sizeof (Vbe));
    ZeroMem ((VOID *)(UINTN)mVbePhys, SSE42HV_GFX_VBE_BUFFER_SIZE);
    if (GfxRealModeInt10 (0x4F00, 0, 0, 0, (UINT32)(mVbePhys >> 4),
                          (UINT16)(mVbePhys & 0xF), &Vbe)) {
      Raw = (UINT8 *)(UINTN)mVbePhys;
      DEBUG ((
        DEBUG_ERROR,
        "[Gfx] VBE 4F00: AX=0x%x signature=%c%c%c%c version=%u\n",
        (UINT32)(Vbe.E.EAX & 0xFFFF),
        (UINT32)Raw[0], (UINT32)Raw[1], (UINT32)Raw[2], (UINT32)Raw[3],
        (UINT32)*(UINT16 *)(Raw + 4)
        ));
    } else {
      DEBUG ((DEBUG_ERROR, "[Gfx] VBE 4F00 thunk call failed\n"));
    }
  }

  Mode = GfxGetVbeCurrentMode ();
  if ((Mode != 0xFFFF) && (Mode >= 0x0100) && GfxGetVbeModeInfo (Mode, &Info)) {
    if (GfxVbeModeToMode (&Info, Mode, &mEntryVbeMode)) {
      mEntryVbeValid = TRUE;
      DEBUG ((
        DEBUG_ERROR,
        "[Gfx] VBE current mode 0x%x: %ux%ux%u stride=%u base=0x%lx\n",
        Mode,
        mEntryVbeMode.Width, mEntryVbeMode.Height,
        mEntryVbeMode.BytesPerPixel * 8, mEntryVbeMode.Stride,
        mEntryVbeMode.Base
        ));
    }
  }
}

// ---------------------------------------------------------------------------
// Public entry points
// ---------------------------------------------------------------------------

VOID
Sse42HvGfxVideoInit (
  IN BOOLEAN                Enable,
  IN EFI_PHYSICAL_ADDRESS   MaxLowAddress
  )
{
  if (mVideoInitDone) {
    return;
  }
  mVideoInitDone = TRUE;
  mVideoEnabled  = Enable;
  if (!mVideoEnabled) {
    return;
  }

  GfxCacheGopMode ();

  if (GfxPrepareThunk (MaxLowAddress)) {
    GfxCacheEntryVbeMode ();
  }
}

VOID
Sse42HvGfxVideoRefresh (
  VOID
  )
{
  if (!mVideoEnabled || !mVideoInitDone) {
    return;
  }
  //
  // The driver can load before the firmware's video driver (measured on the
  // legacy Clover path, where the entry banner has no console yet), and the OS
  // loader may change the mode after entry.  Refresh at ReadyToBoot and again
  // just before the deferred launch, while boot services are live.
  //
  GfxCacheGopMode ();
  if (mThunkReady) {
    GfxCacheEntryVbeMode ();
  }
}

BOOLEAN
Sse42HvGfxVideoSelectMode (
  OUT SSE42HV_GFX_MODE  *Mode
  )
{
  if ((Mode == NULL) || !mVideoEnabled || !mVideoInitDone) {
    return FALSE;
  }
  ZeroMem (Mode, sizeof (*Mode));

  //
  // 1. The current VBE mode.  This is the only source that survives a mode
  //    switch after ExitBootServices.
  //
  if (mThunkReady && GfxSelectVbeCurrentMode (Mode)) {
    DEBUG ((DEBUG_ERROR, "[Gfx] current mode from VBE: 0x%x %ux%ux%u base=0x%lx\n",
            Mode->VbeMode, Mode->Width, Mode->Height,
            Mode->BytesPerPixel * 8, Mode->Base));
    return TRUE;
  }

  //
  // 2. The GOP mode cached at entry, if it still looks plausible.
  //
  if (mGopValid && Sse42HvGfxModeValidate (&mGopMode)) {
    CopyMem (Mode, &mGopMode, sizeof (*Mode));
    Mode->Source = SSE42HV_GFX_SRC_GOP;
    DEBUG ((DEBUG_ERROR, "[Gfx] current mode from GOP cache: %ux%ux%u base=0x%lx\n",
            Mode->Width, Mode->Height, Mode->BytesPerPixel * 8, Mode->Base));
    return TRUE;
  }

  //
  // 3. The VBE mode observed at entry, if GOP was text-only/absent and the
  //    controller still exists.
  //
  if (mEntryVbeValid && Sse42HvGfxModeValidate (&mEntryVbeMode)) {
    CopyMem (Mode, &mEntryVbeMode, sizeof (*Mode));
    Mode->Source = SSE42HV_GFX_SRC_VBE_ENTRY;
    DEBUG ((DEBUG_ERROR, "[Gfx] current mode from VBE entry cache: %ux%ux%u base=0x%lx\n",
            Mode->Width, Mode->Height, Mode->BytesPerPixel * 8, Mode->Base));
    return TRUE;
  }

  return FALSE;
}

BOOLEAN
Sse42HvGfxVideoGetVbeCurrentMode (
  OUT UINT16  *Mode
  )
{
  UINT16  Current;

  if ((Mode == NULL) || !mThunkReady) {
    return FALSE;
  }
  Current = GfxGetVbeCurrentMode ();
  if (Current == 0xFFFF) {
    return FALSE;
  }
  *Mode = Current;
  return TRUE;
}

BOOLEAN
Sse42HvGfxVideoGetVbeModeInfo (
  IN  UINT16              Mode,
  OUT SSE42HV_GFX_MODE    *ModeOut
  )
{
  SSE42HV_VBE_MODE_INFO  Info;

  if ((ModeOut == NULL) || !mThunkReady) {
    return FALSE;
  }
  if (!GfxGetVbeModeInfo (Mode, &Info)) {
    return FALSE;
  }
  return GfxVbeModeToMode (&Info, Mode, ModeOut);
}

BOOLEAN
Sse42HvGfxVideoPickVbeMode (
  OUT UINT16  *Mode
  )
{
  UINT32                 Number;
  UINT32                 BestScore;
  UINT16                 BestMode;
  UINT16                 Current;
  SSE42HV_VBE_MODE_INFO  Info;
  SSE42HV_GFX_MODE       ModeInfo;
  BOOLEAN                Found;

  if ((Mode == NULL) || !mThunkReady) {
    return FALSE;
  }

  BestMode  = 0;
  BestScore = 0;
  Found     = FALSE;

  //
  // Scan the standard VBE 1.2/2.0 graphics-mode range (0x100..0x14F) through
  // the real-mode BIOS instead of hard-coding a table.  Bochs' VBE numbering
  // is not identical to VESA's (its 800x600x32 is 0x143, measured in
  // docs/V59_AUDIT_AND_GFX_PANIC.md), so a scan is the only honest way to be
  // firmware-independent.  Unsupported numbers answer "not supported" and are
  // skipped; a mode is accepted only after the same parser the panic path uses
  // validates it.
  //
  for (Number = 0x100; Number <= 0x14F; Number++) {
    UINT32  Area;
    UINT32  Score;

    if (!GfxGetVbeModeInfo ((UINT16)Number, &Info)) {
      continue;
    }
    if (!GfxVbeModeToMode (&Info, (UINT16)Number, &ModeInfo)) {
      continue;
    }
    if ((ModeInfo.Width > SSE42HV_BOOTMENU_MAX_WIDTH) ||
        (ModeInfo.Height > SSE42HV_BOOTMENU_MAX_HEIGHT)) {
      continue;
    }
    if ((ModeInfo.Width < 640) || (ModeInfo.Height < 480)) {
      continue;
    }
    Area  = ModeInfo.Width * ModeInfo.Height;
    Score = Area * 4;
    if (ModeInfo.BytesPerPixel == 4) {
      Score += 2;
    } else if (ModeInfo.BytesPerPixel == 3) {
      Score += 1;
    }
    if (!Found || (Score > BestScore)) {
      Found     = TRUE;
      BestScore = Score;
      BestMode  = (UINT16)Number;
    }
  }

  if (!Found) {
    DEBUG ((DEBUG_ERROR, "[Gfx] no usable VBE graphics mode in 0x100..0x14F\n"));
    return FALSE;
  }
  DEBUG ((DEBUG_ERROR, "[Gfx] VBE scan picked mode 0x%x (%ux%ux%u)\n",
          BestMode, ModeInfo.Width, ModeInfo.Height, ModeInfo.BytesPerPixel * 8));

  //
  // If the current mode already is the winner, the caller does not need to set
  // it (and must not "restore" a mode that was already there).
  //
  Current = GfxGetVbeCurrentMode ();
  if (Current == BestMode) {
    *Mode = 0xFFFF;
    DEBUG ((DEBUG_ERROR, "[Gfx] VBE graphics mode already current: 0x%x\n", BestMode));
    return TRUE;
  }

  *Mode = BestMode;
  return TRUE;
}

BOOLEAN
Sse42HvGfxVideoSetVbeMode (
  IN UINT16  Mode
  )
{
  IA32_REGISTER_SET  Regs;
  volatile UINTN     Spin;

  if (!mThunkReady || (Mode < 0x0100)) {
    return FALSE;
  }
  ZeroMem (&Regs, sizeof (Regs));
  if (!GfxRealModeInt10 (0x4F02, (UINT16)(Mode | 0x4000), 0, 0, 0, 0, &Regs)) {
    return FALSE;
  }
  if ((Regs.E.EAX & 0xFFFF) != 0x004F) {
    return FALSE;
  }
  //
  // Give a synchronous VBE mode set a bounded settling window; the next
  // 4F03/4F01 calls then describe the mode that is actually on screen.
  //
  for (Spin = 0; Spin < 100000; Spin++) {
    CpuPause ();
  }
  DEBUG ((DEBUG_ERROR, "[Gfx] set VBE mode 0x%x (linear)\n", Mode));
  return TRUE;
}

VOID
Sse42HvGfxVideoSetTextMode (
  VOID
  )
{
  IA32_REGISTER_SET  Regs;
  volatile UINTN     Spin;

  if (!mThunkReady) {
    return;
  }
  ZeroMem (&Regs, sizeof (Regs));
  if (!GfxRealModeInt10 (0x0003, 0, 0, 0, 0, 0, &Regs)) {
    return;
  }
  for (Spin = 0; Spin < 100000; Spin++) {
    CpuPause ();
  }
  DEBUG ((DEBUG_ERROR, "[Gfx] restored VGA text mode 3\n"));
}

BOOLEAN
Sse42HvGfxVideoThunkReady (
  VOID
  )
{
  return mThunkReady;
}
