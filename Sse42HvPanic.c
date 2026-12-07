/** @file
  Hardware-profile panic path: paint, record, halt.  See Sse42HvPanic.h.

  Design constraints, all deliberate:
    * No boot services on any fatal path.  The screen is written straight into
      the 80x25 text buffer at 0xB8000 (the mechanism the hardware milestone
      block already proves works on the legacy-Clover path).
    * No floating point, no PrintLib, no 64-bit division: the module is compiled
      with -mno-sse/-mno-mmx and must be safe in VMX root.
    * Idempotent painting.  Fatal handlers that already know their state paint
      first; the generic halt sink at the bottom of the trampoline then only
      halts.
    * The platform reset (8042 0x64/0xFE) is PCD-gated and DEFAULT OFF.  A
      frozen screen is the evidence; a reboot destroys it.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include "Sse42HvPanic.h"
#include "Sse42HvGfxPanic.h"
#include "Sse42HvVersion.h"

//
// The 80x25 colour text buffer.  Attribute 0x0F = white on black; 0x4F = white
// on red (banner); 0x0E = yellow; 0x0B = cyan; 0x07 = grey.
//
#define SSE42HV_VGA_BASE          ((volatile UINT16 *)(UINTN)0xB8000)
#define SSE42HV_VGA_COLS          80
#define SSE42HV_VGA_ROWS          25
#define SSE42HV_ATTR_NORMAL       0x0F
#define SSE42HV_ATTR_BANNER       0x4F
#define SSE42HV_ATTR_ALERT        0x0E
#define SSE42HV_ATTR_INFO         0x0B
#define SSE42HV_ATTR_DIM          0x07

//
// Previous-run record.  It lives in one reserved page at a fixed candidate
// address below 1 GiB (the board has at least 1 GiB; if allocation fails the
// record is simply disabled).  A warm reset normally preserves DRAM; a cold
// boot or a BIOS memory-init pass destroys the magic and the record is ignored.
//
#define SSE42HV_PANIC_RECORD_MAGIC    0x5353453432485631ULL  /* "SSE42HV1" */
#define SSE42HV_PANIC_RECORD_VERSION  1u

#define SSE42HV_PANIC_RECORD_CANDIDATES  16
#define SSE42HV_PANIC_RECORD_PAGE        0x1000ULL
#define SSE42HV_PANIC_RECORD_MIN_ADDR    0x00100000ULL
#define SSE42HV_PANIC_RECORD_MAX_ADDR    0x40000000ULL

typedef struct {
  UINT64  Magic;
  UINT32  Version;
  UINT32  Sequence;
  UINT32  StageTick;
  UINT32  PostCode;
  UINT32  Reason;
  UINT32  Path;
  UINT32  CpuIndex;
  UINT32  ApicId;
  UINT32  Reserved;
  UINT64  Rip;
  UINT64  Cr0;
  UINT64  Cr3;
  UINT64  Cr4;
  UINT64  Efer;
  UINT64  ExitCount;
  CHAR8   Stage[64];
  UINT64  Checksum;
} SSE42HV_PANIC_RECORD;

STATIC CONST EFI_PHYSICAL_ADDRESS  mRecordCandidates[SSE42HV_PANIC_RECORD_CANDIDATES] = {
  //
  // Conventional low RAM, one page below the S3 park slot (0x9F000) and above
  // the AP stubs (0x8E000..0x94000).  Firmware usually leaves 0x97000..0x9EFFF
  // free, and a warm reset preserves it.  These are tried first because the
  // top-of-1-GiB window below was NOT free on the Bochs/legacy probe.
  //
  0x9E000ULL, 0x9D000ULL, 0x9C000ULL, 0x9B000ULL,
  0x9A000ULL, 0x99000ULL, 0x98000ULL, 0x97000ULL,
  //
  // High fallbacks.  All are below 1 GiB, inside RAM on the target boards, and
  // allocation fails cleanly (record disabled) if firmware owns them.  The list
  // deliberately avoids 0x3F000000, which the debug-ring transport prefers
  // (DxeMain.c's ring hints): the two run-time claimants must not collide even
  // though only one of them is enabled in any shipped profile.
  //
  0x3EF00000ULL, 0x3EE00000ULL, 0x3ED00000ULL, 0x3EC00000ULL,
  0x3EB00000ULL, 0x3EA00000ULL, 0x3E900000ULL, 0x3E700000ULL
};

STATIC EFI_PHYSICAL_ADDRESS  mRecordPhys;
STATIC UINT32                mRecordSequence;
STATIC CHAR8                 mStageText[64];
STATIC UINT8                 mStageTick;
STATIC BOOLEAN               mPanicShown;
STATIC BOOLEAN               mPanicIsBsp;

//
// Shadow of the 80x25 text screen.  The VGA writes below are the primary
// screen; this copy is what the graphics renderer blits into the linear
// framebuffer when the display is not in text mode any more (audit N-2).
//
STATIC CHAR8  mShadow[SSE42HV_VGA_ROWS][SSE42HV_VGA_COLS];
STATIC UINT8  mShadowAttr[SSE42HV_VGA_ROWS][SSE42HV_VGA_COLS];

volatile UINT8  gSse42HvPanicInProgress = 0;

// ---------------------------------------------------------------------------
// VGA text primitives
// ---------------------------------------------------------------------------

STATIC
VOID
VgaPutChar (
  IN UINTN  Row,
  IN UINTN  Col,
  IN CHAR8  Ch,
  IN UINT8  Attr
  )
{
  if ((Row >= SSE42HV_VGA_ROWS) || (Col >= SSE42HV_VGA_COLS)) {
    return;
  }
  mShadow[Row][Col]     = Ch;
  mShadowAttr[Row][Col] = Attr;
  SSE42HV_VGA_BASE[Row * SSE42HV_VGA_COLS + Col] =
    (UINT16)(((UINT16)Attr << 8) | (UINT8)Ch);
}

STATIC
VOID
VgaClear (
  IN UINT8  Attr
  )
{
  UINTN  Row;
  UINTN  Col;

  for (Row = 0; Row < SSE42HV_VGA_ROWS; Row++) {
    for (Col = 0; Col < SSE42HV_VGA_COLS; Col++) {
      VgaPutChar (Row, Col, ' ', Attr);
    }
  }
}

STATIC
VOID
VgaWriteAscii (
  IN UINTN        Row,
  IN UINT8        Attr,
  IN CONST CHAR8  *Text
  )
{
  UINTN    Col;
  BOOLEAN  Done;

  Done = FALSE;
  for (Col = 0; Col < SSE42HV_VGA_COLS; Col++) {
    CHAR8  Ch = ' ';

    if (!Done) {
      if (Text == NULL) {
        Done = TRUE;
      } else {
        Ch = Text[Col];
        if (Ch == '\0') {
          Done = TRUE;
          Ch   = ' ';
        }
      }
    }
    if ((Ch < 0x20) || (Ch > 0x7E)) {
      Ch = ' ';
    }
    VgaPutChar (Row, Col, Ch, Attr);
  }
}

// ---------------------------------------------------------------------------
// Tiny ASCII formatting (no PrintLib: this must be safe in VMX root, and a
// 64-bit decimal division would pull in a compiler helper)
// ---------------------------------------------------------------------------

STATIC
CHAR8
*AppendStr (
  IN CHAR8        *Line,
  IN UINTN        Pos,
  IN UINTN        Max,
  IN CONST CHAR8  *Text
  )
{
  UINTN  i;

  if (Text == NULL) {
    return Line;
  }
  for (i = 0; (Text[i] != '\0') && (Pos + 1 < Max); i++) {
    Line[Pos++] = Text[i];
  }
  Line[Pos] = '\0';
  return Line;
}

STATIC
CHAR8
*AppendHex (
  IN CHAR8    *Line,
  IN UINTN    Pos,
  IN UINTN    Max,
  IN UINT64   Value,
  IN UINTN    Digits
  )
{
  STATIC CONST CHAR8  Hex[] = "0123456789ABCDEF";
  UINTN               i;

  for (i = Digits; i > 0; i--) {
    if (Pos + 1 >= Max) {
      break;
    }
    Line[Pos++] = Hex[(Value >> ((i - 1) * 4)) & 0xF];
  }
  Line[Pos] = '\0';
  return Line;
}

STATIC
CHAR8
*AppendDec (
  IN CHAR8   *Line,
  IN UINTN   Pos,
  IN UINTN   Max,
  IN UINT32  Value
  )
{
  CHAR8   Digits[12];
  UINTN   Count = 0;
  UINTN   i;

  do {
    Digits[Count++] = (CHAR8)('0' + (Value % 10));
    Value /= 10;
  } while ((Value != 0) && (Count < sizeof (Digits)));

  for (i = Count; i > 0; i--) {
    if (Pos + 1 >= Max) {
      break;
    }
    Line[Pos++] = Digits[i - 1];
  }
  Line[Pos] = '\0';
  return Line;
}

STATIC
CHAR8
TickChar (
  IN UINT8  Tick
  )
{
  if (Tick < 10) {
    return (CHAR8)('0' + Tick);
  }
  if (Tick < 36) {
    return (CHAR8)('A' + (Tick - 10));
  }
  return '?';
}

// ---------------------------------------------------------------------------
// Previous-run record
// ---------------------------------------------------------------------------

STATIC
UINT64
RecordChecksum (
  IN CONST SSE42HV_PANIC_RECORD  *Record
  )
{
  CONST UINT8  *Bytes = (CONST UINT8 *)Record;
  UINTN        Index;
  UINT64       Sum = 0;

  for (Index = 0; Index < OFFSET_OF (SSE42HV_PANIC_RECORD, Checksum); Index++) {
    Sum += Bytes[Index];
  }
  return Sum;
}

STATIC
BOOLEAN
RecordIsValid (
  IN CONST SSE42HV_PANIC_RECORD  *Record
  )
{
  if (Record->Magic != SSE42HV_PANIC_RECORD_MAGIC) {
    return FALSE;
  }
  if (Record->Version != SSE42HV_PANIC_RECORD_VERSION) {
    return FALSE;
  }
  if (Record->Stage[sizeof (Record->Stage) - 1] != '\0') {
    return FALSE;
  }
  return (BOOLEAN)(Record->Checksum == RecordChecksum (Record));
}

STATIC
VOID
RecordWrite (
  IN CONST CHAR8  *Stage,
  IN UINT32       Path,
  IN UINT32       PostCode,
  IN UINT32       Reason,
  IN UINT64       Rip,
  IN UINT64       Cr0,
  IN UINT64       Cr3,
  IN UINT64       Cr4,
  IN UINT64       Efer,
  IN UINT32       CpuIndex,
  IN UINT32       ApicId,
  IN UINT32       ExitCount
  )
{
  SSE42HV_PANIC_RECORD  Record;
  UINTN                 CopyLen;

  if (mRecordPhys == 0) {
    return;
  }

  ZeroMem (&Record, sizeof (Record));
  Record.Magic     = SSE42HV_PANIC_RECORD_MAGIC;
  Record.Version   = SSE42HV_PANIC_RECORD_VERSION;
  Record.Sequence  = ++mRecordSequence;
  Record.StageTick = mStageTick;
  Record.PostCode  = PostCode;
  Record.Reason    = Reason;
  Record.Path      = Path;
  Record.CpuIndex  = CpuIndex;
  Record.ApicId    = ApicId;
  Record.Rip       = Rip;
  Record.Cr0       = Cr0;
  Record.Cr3       = Cr3;
  Record.Cr4       = Cr4;
  Record.Efer      = Efer;
  Record.ExitCount = ExitCount;
  CopyLen = 0;
  if (Stage != NULL) {
    while ((CopyLen + 1 < sizeof (Record.Stage)) && (Stage[CopyLen] != '\0')) {
      Record.Stage[CopyLen] = Stage[CopyLen];
      CopyLen++;
    }
  }
  Record.Stage[CopyLen] = '\0';
  Record.Checksum = RecordChecksum (&Record);

  CopyMem ((VOID *)(UINTN)mRecordPhys, &Record, sizeof (Record));
  MemoryFence ();
}

STATIC
VOID
ShowPreviousRecord (
  IN CONST SSE42HV_PANIC_RECORD  *Record
  )
{
  CHAR8  Line[SSE42HV_VGA_COLS + 1];
  UINTN  Pos;

  if (Record == NULL) {
    VgaWriteAscii (3, SSE42HV_ATTR_DIM,
                   "PREVIOUS RUN: none (cold boot, first boot, or DRAM lost)");
    VgaWriteAscii (4, SSE42HV_ATTR_DIM, "");
    VgaWriteAscii (5, SSE42HV_ATTR_DIM, "");
    return;
  }

  Pos = 0;
  AppendStr (Line, Pos, sizeof (Line), "PREVIOUS RUN: stage=");
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), Record->Stage);
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), "  tick=");
  Pos = AsciiStrLen (Line);
  AppendDec (Line, Pos, sizeof (Line), (UINT32)Record->StageTick);
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), "  post=0x");
  Pos = AsciiStrLen (Line);
  AppendHex (Line, Pos, sizeof (Line), (UINT64)Record->PostCode, 2);
  VgaWriteAscii (3, SSE42HV_ATTR_INFO, Line);

  Pos = 0;
  AppendStr (Line, Pos, sizeof (Line), "PREVIOUS: path=");
  Pos = AsciiStrLen (Line);
  AppendDec (Line, Pos, sizeof (Line), Record->Path);
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), " reason=");
  Pos = AsciiStrLen (Line);
  AppendDec (Line, Pos, sizeof (Line), Record->Reason);
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), " cpu=");
  Pos = AsciiStrLen (Line);
  AppendDec (Line, Pos, sizeof (Line), Record->CpuIndex);
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), " rip=0x");
  Pos = AsciiStrLen (Line);
  AppendHex (Line, Pos, sizeof (Line), Record->Rip, 16);
  VgaWriteAscii (4, SSE42HV_ATTR_INFO, Line);

  Pos = 0;
  AppendStr (Line, Pos, sizeof (Line), "PREVIOUS: cr0=0x");
  Pos = AsciiStrLen (Line);
  AppendHex (Line, Pos, sizeof (Line), Record->Cr0, 16);
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), " cr3=0x");
  Pos = AsciiStrLen (Line);
  AppendHex (Line, Pos, sizeof (Line), Record->Cr3, 16);
  VgaWriteAscii (5, SSE42HV_ATTR_INFO, Line);
}

// ---------------------------------------------------------------------------
// Banner / stage tick / previous-run initialisation
// ---------------------------------------------------------------------------

VOID
Sse42HvPanicBanner (
  VOID
  )
{
  if (!FeaturePcdGet (PcdSse42HvHwConsole)) {
    return;
  }

  VgaWriteAscii (0, SSE42HV_ATTR_BANNER, "Sse42Hv: driver entry");
  VgaPutChar (0, SSE42HV_VGA_COLS - 1, '0', SSE42HV_ATTR_BANNER);
  VgaWriteAscii (1, SSE42HV_ATTR_NORMAL, "stage 0: driver entry (before CPU gate)");

  mStageTick = 0;
  AppendStr (mStageText, 0, sizeof (mStageText), "driver entry");
  IoWrite8 (0x80, 0x50);
}

//
// Identity banner.  Five ASCII lines, rows 2..6, so the hardware milestone
// block (rows 8..15, eight lines) is untouched and the panic screen can still
// clear the whole screen from row 0 when a fatal path fires.
//
// Both channels are written on every profile, independent of
// PcdSse42HvHwConsole and independent of the serial switch: the board has no
// serial ports, so gST->ConOut plus the 0xB8000 text buffer are the visible
// copies, and one DEBUG_ERROR mirror line makes the same identity readable in
// a COM2 capture.  Nothing here blocks: the only added time is that one
// bounded debug line (the serial writer has its own deadline) plus the five
// console writes.
//
// ASCII substitutions, stated because the source is deliberately ASCII-only:
//   * the heart emoji in the support text is replaced by a '*' marker /
//     '=' rule line (the UEFI console font has no emoji glyph);
//   * the coffee-cup emoji is replaced by '*';
//   * the accented 'é' in the copyright holder is transliterated to 'e', the
//     standard ASCII form of the same name (UTF-8 would not render on a
//     code-page console or in the 8x16 font).
//
STATIC CONST CHAR8  *mBannerLines[] = {
  SSE42HV_PROJECT_NAME " - " SSE42HV_PROJECT_SUMMARY,
  "Version " SSE42HV_VERSION_STRING,
  SSE42HV_COPYRIGHT_LINE,
  "Emulated features, not hardware capabilities - see NOTICE",
  "Support the project: " SSE42HV_SUPPORT_URL
};

STATIC
VOID
BannerLine (
  IN UINTN        Row,
  IN CONST CHAR8  *Ascii,
  IN UINT8        Attr
  )
{
  CHAR16  Wide[SSE42HV_VGA_COLS + 1];

  VgaWriteAscii (Row, Attr, Ascii);

  if ((gST != NULL) && (gST->ConOut != NULL) && (gST->ConOut->OutputString != NULL)) {
    AsciiStrToUnicodeStrS (Ascii, Wide, SSE42HV_VGA_COLS + 1);
    gST->ConOut->OutputString (gST->ConOut, Wide);
    gST->ConOut->OutputString (gST->ConOut, L"\r\n");
  }
}

VOID
Sse42HvBanner (
  VOID
  )
{
  UINTN  Index;
  UINTN  Row;

  //
  // Put the firmware console on the same rows the VGA copy uses, so the two
  // channels agree and the five lines cannot scroll a 25-row screen.  A console
  // that does not support cursor addressing (a serial terminal) just returns an
  // error here; the OutputString calls below still deliver the text.
  //
  if ((gST != NULL) && (gST->ConOut != NULL) && (gST->ConOut->SetCursorPosition != NULL)) {
    gST->ConOut->SetCursorPosition (gST->ConOut, 0, 2);
  }

  for (Index = 0; Index < ARRAY_SIZE (mBannerLines); Index++) {
    Row = 2 + Index;
    //
    // Row 2 carries the project name in the same white-on-red as the hardware
    // banner; the rest is white-on-black with the support URL in yellow.
    //
    BannerLine (Row, mBannerLines[Index],
                (Index == 0) ? SSE42HV_ATTR_BANNER :
                ((Index == ARRAY_SIZE (mBannerLines) - 1) ? SSE42HV_ATTR_ALERT : SSE42HV_ATTR_NORMAL));
  }

  //
  // The COM2 mirror is a debug line, not the banner's transport: a missing
  // UART cannot hide the banner (ConOut and 0xB8000 were already written), and
  // the line is bounded by the serial library's deadline.
  //
  DEBUG ((
    DEBUG_ERROR,
    "[Sse42Hv] banner: %a - %a | Version %a | %a | %a\n",
    SSE42HV_PROJECT_NAME,
    SSE42HV_PROJECT_SUMMARY,
    SSE42HV_VERSION_STRING,
    SSE42HV_COPYRIGHT_LINE,
    SSE42HV_SUPPORT_URL
    ));
}

//
// N-1 (audit): a record candidate is only considered when the UEFI memory map
// says it is free conventional RAM.  The old code simply called AllocatePages
// at 16 fixed addresses and relied on the firmware to refuse the ones it owned;
// this makes the assumption checked instead of assumed.
//
STATIC
BOOLEAN
RecordPageIsConventional (
  IN CONST EFI_MEMORY_DESCRIPTOR  *MemoryMap,
  IN UINTN                        DescriptorCount,
  IN UINTN                        DescriptorSize,
  IN EFI_PHYSICAL_ADDRESS         Page
  )
{
  UINTN                          Index;
  CONST EFI_MEMORY_DESCRIPTOR    *Descriptor;
  UINT64                         RangeStart;
  UINT64                         RangeEnd;

  if ((MemoryMap == NULL) || (DescriptorSize < sizeof (EFI_MEMORY_DESCRIPTOR))) {
    return FALSE;
  }
  for (Index = 0; Index < DescriptorCount; Index++) {
    Descriptor = (CONST EFI_MEMORY_DESCRIPTOR *)
                 ((CONST UINT8 *)MemoryMap + Index * DescriptorSize);
    if (Descriptor->Type != EfiConventionalMemory) {
      continue;
    }
    RangeStart = Descriptor->PhysicalStart;
    RangeEnd   = Descriptor->PhysicalStart +
                 Descriptor->NumberOfPages * SSE42HV_PANIC_RECORD_PAGE;
    if ((Page >= RangeStart) &&
        (Page + SSE42HV_PANIC_RECORD_PAGE <= RangeEnd)) {
      return TRUE;
    }
  }
  return FALSE;
}

//
// Last-resort discovery: the lowest free page in the window that is not
// handed out by any of the fixed candidates.  Deterministic for a given memory
// map, which is the best that can be done without persistent storage.
//
STATIC
EFI_PHYSICAL_ADDRESS
RecordDiscoverPage (
  IN CONST EFI_MEMORY_DESCRIPTOR  *MemoryMap,
  IN UINTN                        DescriptorCount,
  IN UINTN                        DescriptorSize,
  IN EFI_PHYSICAL_ADDRESS         Lowest,
  IN EFI_PHYSICAL_ADDRESS         Highest
  )
{
  UINTN                          Index;
  UINTN                          Candidate;
  CONST EFI_MEMORY_DESCRIPTOR    *Descriptor;
  EFI_PHYSICAL_ADDRESS           Best;
  EFI_PHYSICAL_ADDRESS           Page;
  UINT64                         RangeEnd;

  Best = 0;
  if ((MemoryMap == NULL) || (DescriptorSize < sizeof (EFI_MEMORY_DESCRIPTOR))) {
    return 0;
  }
  for (Index = 0; Index < DescriptorCount; Index++) {
    Descriptor = (CONST EFI_MEMORY_DESCRIPTOR *)
                 ((CONST UINT8 *)MemoryMap + Index * DescriptorSize);
    if (Descriptor->Type != EfiConventionalMemory) {
      continue;
    }
    RangeEnd = Descriptor->PhysicalStart +
               Descriptor->NumberOfPages * SSE42HV_PANIC_RECORD_PAGE;
    if (RangeEnd <= Lowest) {
      continue;
    }
    Page = (Descriptor->PhysicalStart + SSE42HV_PANIC_RECORD_PAGE - 1) &
           ~(SSE42HV_PANIC_RECORD_PAGE - 1);
    if (Page < Lowest) {
      Page = (Lowest + SSE42HV_PANIC_RECORD_PAGE - 1) &
             ~(SSE42HV_PANIC_RECORD_PAGE - 1);
    }
    if (Page + SSE42HV_PANIC_RECORD_PAGE > RangeEnd) {
      continue;
    }
    if (Page >= Highest) {
      continue;
    }
    for (Candidate = 0; Candidate < SSE42HV_PANIC_RECORD_CANDIDATES; Candidate++) {
      if (mRecordCandidates[Candidate] == Page) {
        break;
      }
    }
    if (Candidate != SSE42HV_PANIC_RECORD_CANDIDATES) {
      continue;                     // already tried (and failed) above
    }
    if ((Best == 0) || (Page < Best)) {
      Best = Page;
    }
  }
  return Best;
}

VOID
Sse42HvPanicRecordInit (
  VOID
  )
{  EFI_PHYSICAL_ADDRESS  Addr;
  EFI_PHYSICAL_ADDRESS  Keep;
  BOOLEAN               KeepValid;
  UINTN                 Index;
  SSE42HV_PANIC_RECORD  Record;
  BOOLEAN               HaveRecord;
  EFI_MEMORY_DESCRIPTOR *MemoryMap;
  UINTN                 DescriptorSize;
  UINTN                 DescriptorCount;
  UINTN                 MapKey;
  UINT32                DescriptorVersion;
  EFI_STATUS            MapStatus;
  BOOLEAN               MapUsable;

  if (!FeaturePcdGet (PcdSse42HvHwConsole)) {
    return;
  }
  if ((gBS == NULL) || (gBS->AllocatePages == NULL) || (gBS->FreePages == NULL)) {
    VgaWriteAscii (3, SSE42HV_ATTR_DIM,
                   "PREVIOUS RUN: record unavailable (no boot services)");
    return;
  }

  //
  // N-1 (audit): the record page must not be an assumed address.  Read the
  // UEFI memory map first and only touch candidates the map describes as free
  // conventional RAM.  If none of the fixed candidates is free, discover one
  // more candidate from the map itself (the lowest free page in the same
  // below-1-GiB window).  The fixed list still comes first: it is what makes
  // the page likely to be the same one on the next boot after a warm reset.
  //
  MemoryMap    = NULL;
  DescriptorSize = 0;
  DescriptorCount = 0;
  MapUsable    = FALSE;
  MapStatus    = EFI_SUCCESS;
  {
    UINTN  Size = 32 * 1024;

    if (gBS->AllocatePool != NULL) {
      if (!EFI_ERROR (gBS->AllocatePool (EfiBootServicesData, Size, (VOID **)&MemoryMap))) {
        MapStatus = gBS->GetMemoryMap (&Size, MemoryMap, &MapKey,
                                       &DescriptorSize, &DescriptorVersion);
        if (MapStatus == EFI_BUFFER_TOO_SMALL) {
          gBS->FreePool (MemoryMap);
          Size += 8 * DescriptorSize;
          if (!EFI_ERROR (gBS->AllocatePool (EfiBootServicesData, Size, (VOID **)&MemoryMap))) {
            MapStatus = gBS->GetMemoryMap (&Size, MemoryMap, &MapKey,
                                           &DescriptorSize, &DescriptorVersion);
          }
        }
        if (!EFI_ERROR (MapStatus) && (DescriptorSize != 0)) {
          DescriptorCount = Size / DescriptorSize;
          MapUsable       = TRUE;
        }
      }
    }
  }

  Keep       = 0;
  KeepValid  = FALSE;
  HaveRecord = FALSE;
  ZeroMem (&Record, sizeof (Record));
  for (Index = 0; Index < SSE42HV_PANIC_RECORD_CANDIDATES; Index++) {
    Addr = mRecordCandidates[Index];
    if (MapUsable &&
        !RecordPageIsConventional (MemoryMap, DescriptorCount, DescriptorSize, Addr)) {
      continue;
    }
    if (EFI_ERROR (gBS->AllocatePages (AllocateAddress, EfiReservedMemoryType, 1, &Addr))) {
      continue;
    }
    if (Keep == 0) {
      Keep = Addr;
      if (RecordIsValid ((CONST SSE42HV_PANIC_RECORD *)(UINTN)Addr)) {
        CopyMem (&Record, (VOID *)(UINTN)Addr, sizeof (Record));
        KeepValid  = TRUE;
        HaveRecord = TRUE;
      }
    } else if (!KeepValid && RecordIsValid ((CONST SSE42HV_PANIC_RECORD *)(UINTN)Addr)) {
      (VOID)gBS->FreePages (Keep, 1);
      Keep = Addr;
      CopyMem (&Record, (VOID *)(UINTN)Addr, sizeof (Record));
      KeepValid  = TRUE;
      HaveRecord = TRUE;
    } else {
      (VOID)gBS->FreePages (Addr, 1);
    }
  }

  //
  // Nothing in the fixed list was free: ask the memory map for one page in the
  // same window.  This is a last resort, not a promise that the page will be
  // the same on the next boot; the fixed list is what normally makes that true.
  //
  if ((Keep == 0) && MapUsable) {
    Addr = RecordDiscoverPage (MemoryMap, DescriptorCount, DescriptorSize,
                               SSE42HV_PANIC_RECORD_MIN_ADDR,
                               SSE42HV_PANIC_RECORD_MAX_ADDR);
    if ((Addr != 0) &&
        !EFI_ERROR (gBS->AllocatePages (AllocateAddress, EfiReservedMemoryType, 1, &Addr))) {
      Keep = Addr;
    }
  }

  if (MapUsable) {
    gBS->FreePool (MemoryMap);
  }

  mRecordPhys = Keep;
  if (mRecordPhys == 0) {
    VgaWriteAscii (3, SSE42HV_ATTR_DIM,
                   "PREVIOUS RUN: no free record page (record disabled)");
  } else if (HaveRecord) {
    ShowPreviousRecord (&Record);
  } else {
    ShowPreviousRecord (NULL);
  }

  DEBUG ((DEBUG_INFO, "[Sse42Hv] previous-run record page: 0x%lx (%s)\n",
          (UINT64)mRecordPhys,
          (mRecordPhys == 0) ? "disabled" : (HaveRecord ? "previous record found" : "blank")));

  //
  // Start this boot's record immediately, so even a reset in the next few
  // milliseconds leaves the entry stage behind.
  //
  RecordWrite ("driver entry", 0, 0x50, 0, 0, 0, 0, 0, 0, 0, 0, 0);
}

VOID
Sse42HvPanicStage (
  IN UINT8         Tick,
  IN CONST CHAR16  *Stage16
  )
{
  CHAR8  Line[SSE42HV_VGA_COLS + 1];
  CHAR8  Stage[64];
  UINTN  Src;
  UINTN  Dst;
  UINTN  Pos;

  if (!FeaturePcdGet (PcdSse42HvHwConsole)) {
    return;
  }

  //
  // CHAR16 -> printable ASCII.  Strip the "Sse42Hv: " prefix and the CR/LF so
  // the stage line reads like a milestone, not like a log record.
  //
  Src = 0;
  if (Stage16 != NULL) {
    while ((Stage16[Src] == L'S') && (Stage16[Src + 1] == L's') &&
           (Stage16[Src + 2] == L'e') && (Stage16[Src + 3] == L'4') &&
           (Stage16[Src + 4] == L'2') && (Stage16[Src + 5] == L'H') &&
           (Stage16[Src + 6] == L'v') && (Stage16[Src + 7] == L':') &&
           (Stage16[Src + 8] == L' ')) {
      Src += 9;
      break;
    }
  }
  Dst = 0;
  while ((Stage16 != NULL) && (Stage16[Src] != L'\0') &&
         (Dst + 1 < sizeof (Stage))) {
    CHAR16  Ch = Stage16[Src++];

    if ((Ch == L'\r') || (Ch == L'\n')) {
      continue;
    }
    if ((Ch < 0x20) || (Ch > 0x7E)) {
      Ch = L' ';
    }
    Stage[Dst++] = (CHAR8)Ch;
  }
  Stage[Dst] = '\0';

  CopyMem (mStageText, Stage, sizeof (mStageText));
  mStageText[sizeof (mStageText) - 1] = '\0';
  mStageTick = Tick;

  Pos = 0;
  AppendStr (Line, Pos, sizeof (Line), "stage ");
  Pos = AsciiStrLen (Line);
  AppendDec (Line, Pos, sizeof (Line), (UINT32)Tick);
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), ": ");
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), Stage);
  VgaWriteAscii (1, SSE42HV_ATTR_NORMAL, Line);

  VgaPutChar (0, SSE42HV_VGA_COLS - 1, TickChar (Tick), SSE42HV_ATTR_BANNER);

  //
  // A POST card is the one channel that works even if the board is in a
  // graphics mode.  0x50..0x5F is the driver's own progress block; the last
  // code lit is the last milestone reached.
  //
  IoWrite8 (0x80, (UINT8)(0x50 + (Tick & 0x0F)));

  RecordWrite (Stage, 0, (UINT32)(0x50 + (Tick & 0x0F)), 0, 0, 0, 0, 0, 0, 0, 0, 0);
}

// ---------------------------------------------------------------------------
// Panic screen
// ---------------------------------------------------------------------------

STATIC
CONST CHAR8 *
PanicPathName (
  IN UINT32  Path
  )
{
  switch (Path) {
    case Sse42HvPanicPathTripleFault:       return "guest triple fault";
    case Sse42HvPanicPathVmEntryGuestState: return "VM-entry failure: guest state";
    case Sse42HvPanicPathVmEntryMsrLoading: return "VM-entry failure: MSR load";
    case Sse42HvPanicPathVmResumeFailure:   return "VMRESUME failed";
    case Sse42HvPanicPathRootGp:            return "root #GP in VMX root";
    case Sse42HvPanicPathRootPf:            return "root #PF in VMX root";
    case Sse42HvPanicPathRootException:     return "unexpected root exception";
    case Sse42HvPanicPathUnhandledExit:     return "unhandled VM exit";
    case Sse42HvPanicPathMachineCheck:      return "guest machine check";
    case Sse42HvPanicPathFailClosed:        return "fail-closed: split brain";
    case Sse42HvPanicPathS3ParkRefusal:     return "S3 refused: AP did not park";
    case Sse42HvPanicPathS3WakeFailure:     return "S3 wake/re-arm failed";
    case Sse42HvPanicPathS3SleepFailure:    return "S3 sleep did not take";
    case Sse42HvPanicPathAcpiFailClose:     return "ACPI sleep state untrusted";
    case Sse42HvPanicPathMadtFailClose:     return "MADT/x2APIC fail-close";
    case Sse42HvPanicPathNoGuestState:      return "no guest state at exit";
    case Sse42HvPanicPathBadCpuState:       return "bad vCPU state at exit";
    case Sse42HvPanicPathTest:              return "PANIC TEST (forced)";
    default:                                return "exit-trampoline halt";
  }
}

STATIC
VOID
PanicLineHex (
  IN UINTN        Row,
  IN UINT8        Attr,
  IN CONST CHAR8  *Label,
  IN UINT64       Value
  )
{
  CHAR8  Line[SSE42HV_VGA_COLS + 1];
  UINTN  Pos;

  Pos = 0;
  AppendStr (Line, Pos, sizeof (Line), Label);
  Pos = AsciiStrLen (Line);
  AppendHex (Line, Pos, sizeof (Line), Value, 16);
  VgaWriteAscii (Row, Attr, Line);
}

VOID
Sse42HvPanicShow (
  IN CONST SSE42HV_PANIC_INFO  *Info
  )
{
  CHAR8  Line[SSE42HV_VGA_COLS + 1];
  UINTN  Pos;
  UINTN  Index;

  if (Info == NULL) {
    return;
  }
  if (mPanicShown) {
    return;
  }
  if (!FeaturePcdGet (PcdSse42HvPanicScreen)) {
    return;
  }

  mPanicShown          = TRUE;
  mPanicIsBsp          = (BOOLEAN)(Info->IsBsp != 0);
  gSse42HvPanicInProgress = 1;

  VgaClear (SSE42HV_ATTR_DIM);

  //
  // Row 0: the banner.  A photograph must be recognisable even if only the top
  // few rows are visible.
  //
  VgaWriteAscii (0, SSE42HV_ATTR_BANNER,
                 "*** Sse42Hv PANIC - CPU HALTED, PLATFORM NOT RESET ***");

  //
  // Row 1: which fatal path fired.
  //
  Pos = 0;
  AppendStr (Line, Pos, sizeof (Line), "FATAL: ");
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), PanicPathName (Info->Path));
  VgaWriteAscii (1, SSE42HV_ATTR_ALERT, Line);

  //
  // Row 2: POST code, failure field, CPU/APIC and exit reason.
  //
  Pos = 0;
  AppendStr (Line, Pos, sizeof (Line), "POST=0x");
  Pos = AsciiStrLen (Line);
  AppendHex (Line, Pos, sizeof (Line), (UINT64)Info->PostCode, 2);
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), " field=0x");
  Pos = AsciiStrLen (Line);
  AppendHex (Line, Pos, sizeof (Line), (UINT64)Info->Field, 2);
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), " cpu=");
  Pos = AsciiStrLen (Line);
  AppendDec (Line, Pos, sizeof (Line), Info->CpuIndex);
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), " apic=0x");
  Pos = AsciiStrLen (Line);
  AppendHex (Line, Pos, sizeof (Line), (UINT64)Info->ApicId, 2);
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), " reason=");
  Pos = AsciiStrLen (Line);
  AppendDec (Line, Pos, sizeof (Line), Info->Reason);
  VgaWriteAscii (2, SSE42HV_ATTR_NORMAL, Line);

  if (Info->HaveVmcs != 0) {
    PanicLineHex (3, SSE42HV_ATTR_NORMAL, "vmcs   rip=0x", Info->VmcsRip);
  } else {
    VgaWriteAscii (3, SSE42HV_ATTR_DIM,
                   "vmcs   rip=n/a (no VMCS current at this fatal path)");
  }
  PanicLineHex (4, SSE42HV_ATTR_NORMAL, "shadow rip=0x", Info->ShadowRip);
  PanicLineHex (5, SSE42HV_ATTR_NORMAL, "rsp=0x", Info->GuestRsp);

  Pos = 0;
  AppendStr (Line, Pos, sizeof (Line), "cr0=0x");
  Pos = AsciiStrLen (Line);
  AppendHex (Line, Pos, sizeof (Line), Info->GuestCr0, 16);
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), " cr3=0x");
  Pos = AsciiStrLen (Line);
  AppendHex (Line, Pos, sizeof (Line), Info->GuestCr3, 16);
  VgaWriteAscii (6, SSE42HV_ATTR_NORMAL, Line);

  Pos = 0;
  AppendStr (Line, Pos, sizeof (Line), "cr4=0x");
  Pos = AsciiStrLen (Line);
  AppendHex (Line, Pos, sizeof (Line), Info->GuestCr4, 16);
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), " efer=0x");
  Pos = AsciiStrLen (Line);
  AppendHex (Line, Pos, sizeof (Line), Info->GuestEfer, 16);
  VgaWriteAscii (7, SSE42HV_ATTR_NORMAL, Line);

  Pos = 0;
  AppendStr (Line, Pos, sizeof (Line), "LMA=");
  Pos = AsciiStrLen (Line);
  AppendDec (Line, Pos, sizeof (Line), (UINT32)((Info->GuestEfer >> 8) & 1));
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), " activity=");
  Pos = AsciiStrLen (Line);
  AppendDec (Line, Pos, sizeof (Line), Info->Activity);
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), " cs=0x");
  Pos = AsciiStrLen (Line);
  AppendHex (Line, Pos, sizeof (Line), (UINT64)Info->CsSel, 4);
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), " ar=0x");
  Pos = AsciiStrLen (Line);
  AppendHex (Line, Pos, sizeof (Line), (UINT64)Info->CsAr, 4);
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), " vmxon=");
  Pos = AsciiStrLen (Line);
  AppendDec (Line, Pos, sizeof (Line), (UINT32)Info->VmxOn);
  VgaWriteAscii (8, SSE42HV_ATTR_NORMAL, Line);

  Pos = 0;
  AppendStr (Line, Pos, sizeof (Line), "qual=0x");
  Pos = AsciiStrLen (Line);
  AppendHex (Line, Pos, sizeof (Line), (UINT64)Info->Qualification, 8);
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), " instrerr=0x");
  Pos = AsciiStrLen (Line);
  AppendHex (Line, Pos, sizeof (Line), (UINT64)Info->InstrError, 8);
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), " exits=");
  Pos = AsciiStrLen (Line);
  AppendDec (Line, Pos, sizeof (Line), Info->ExitCount);
  VgaWriteAscii (9, SSE42HV_ATTR_NORMAL, Line);

  //
  // Row 10: the last eight exit reasons, oldest to newest.  Exit reason 2 is a
  // triple fault, 12 is a control-register access, 28 is a CR access, 48 is an
  // EPT violation, 10 is CPUID - enough to see the shape that led here.
  //
  Pos = 0;
  AppendStr (Line, Pos, sizeof (Line), "last exits: ");
  if (Info->LastExitCount == 0) {
    AppendStr (Line, Pos, sizeof (Line), "(none recorded)");
  } else {
    for (Index = 0; Index < Info->LastExitCount && Index < SSE42HV_PANIC_LAST_EXITS; Index++) {
      Pos = AsciiStrLen (Line);
      AppendHex (Line, Pos, sizeof (Line), (UINT64)Info->LastExitReasons[Index], 2);
      Pos = AsciiStrLen (Line);
      AppendStr (Line, Pos, sizeof (Line), " ");
    }
  }
  VgaWriteAscii (10, SSE42HV_ATTR_INFO, Line);

  PanicLineHex (11, SSE42HV_ATTR_NORMAL, "root rip=0x", Info->RootRip);
  PanicLineHex (12, SSE42HV_ATTR_NORMAL, "cr2=0x", Info->Cr2);

  Pos = 0;
  AppendStr (Line, Pos, sizeof (Line), "last stage: ");
  Pos = AsciiStrLen (Line);
  AppendStr (Line, Pos, sizeof (Line), mStageText);
  VgaWriteAscii (13, SSE42HV_ATTR_INFO, Line);

  VgaWriteAscii (14, SSE42HV_ATTR_ALERT,
                 "PHOTOGRAPH THIS SCREEN, then power-cycle the machine");
  Pos = 0;
  AppendStr (Line, Pos, sizeof (Line), "platform reset: ");
  if (FeaturePcdGet (PcdSse42HvPanicReset)) {
    AppendStr (Line, Pos, sizeof (Line), "ENABLED by PCD (reset issued)");
  } else {
    AppendStr (Line, Pos, sizeof (Line),
               "DISABLED (PcdSse42HvPanicReset=FALSE) - screen stays");
  }
  VgaWriteAscii (15, SSE42HV_ATTR_DIM, Line);

  VgaWriteAscii (17, SSE42HV_ATTR_DIM,
                 "This is the Sse42Hv driver, not a BIOS/Clover message.");

  //
  // The text screen above is the primary, always-available channel.  Now try
  // to paint the same shadow into the current linear framebuffer: after
  // ExitBootServices the OS has usually switched the display to a graphics
  // mode and 0xB8000 is no longer scanned out (audit N-2).  SelectMode tries
  // VBE INT 10h 4F03/4F01 for the OS's *current* mode first, then the GOP mode
  // cached at driver entry.  Every failure here falls through to the text
  // screen and the POST code, which are already painted/armed.
  //
  {
    SSE42HV_GFX_MODE  GfxMode;

    if (Sse42HvGfxSelectMode (&GfxMode)) {
      (VOID)Sse42HvGfxRender (
              (CONST CHAR8 *)mShadow,
              (CONST UINT8 *)mShadowAttr,
              SSE42HV_VGA_ROWS,
              SSE42HV_VGA_COLS,
              &GfxMode
              );
    }
  }

  //
  // The panic path may run from VMX root, where the host identity map marks
  // 0xB8000 write-back.  Flush once so the VGA device sees the whole screen
  // before the CPU freezes (a WB VGA write is normally covered by the chipset
  // MTRRs, but a panic screen is the one write that must not be left in a
  // cache line).  Guest-mode panics before the launch have no VMX to exit and
  // also need no special handling; skip the instruction when there is no VMCS
  // so a broken hypervisor cannot trap the panic itself.
  //
  if (Info->HaveVmcs != 0) {
    AsmWbinvd ();
  }

  //
  // Leave a durable breadcrumb: if the board resets anyway (watchdog, thermal,
  // a reset path we did not remove), the next boot can show this record before
  // the screen is overwritten.
  //
  RecordWrite (
    PanicPathName (Info->Path),
    Info->Path,
    Info->PostCode,
    Info->Reason,
    Info->VmcsRip,
    Info->GuestCr0,
    Info->GuestCr3,
    Info->GuestCr4,
    Info->GuestEfer,
    Info->CpuIndex,
    Info->ApicId,
    Info->ExitCount
    );

  gSse42HvPanicInProgress = 0;
}

VOID
Sse42HvPanicFatalBoot (
  IN UINT32  Path,
  IN UINT8   PostCode,
  IN UINT32  Reason
  )
{
  SSE42HV_PANIC_INFO  Info;

  ZeroMem (&Info, sizeof (Info));
  Info.Path      = Path;
  Info.PostCode  = PostCode;
  Info.Reason    = Reason;
  Info.IsBsp     = 1;
  Info.HaveVmcs  = 0;
  Info.CpuIndex  = 0;

  Sse42HvPanicShow (&Info);
  Sse42HvPanicHalt (PostCode);
}

VOID
EFIAPI
Sse42HvPanicHalt (
  IN UINT8  PostCode
  )
{
  SSE42HV_PANIC_INFO  Info;
  volatile UINTN      Spin;
  UINT32              Toggle;

  if (!mPanicShown) {
    ZeroMem (&Info, sizeof (Info));
    Info.Path     = Sse42HvPanicPathUnknown;
    Info.PostCode = PostCode;
    Info.Reason   = 0;
    Info.IsBsp    = 0;
    Info.HaveVmcs = 0;
    Sse42HvPanicShow (&Info);
  }

  if (FeaturePcdGet (PcdSse42HvHwConsole)) {
    IoWrite8 (0x80, PostCode);
  }

  //
  // The reset is the LAST thing before the frozen loop, and only when the PCD
  // asks for it.  Default FALSE: the screen is the evidence.
  //
  if (FeaturePcdGet (PcdSse42HvPanicReset) && mPanicIsBsp) {
    IoWrite8 (0x64, 0xFE);
    for (Spin = 0; Spin < 100000; Spin++) {
      CpuPause ();
    }
  }

  //
  // Freeze.  On the hardware profile the POST port toggles 0xE0/0xE1 at
  // roughly 1 Hz, so a POST card still shows "the CPU is alive and stopped in
  // the panic path" even if the screen is in a graphics mode and the text
  // write is invisible.  A rig (PcdSse42HvHwConsole FALSE) just spins.
  //
  Toggle = 0;
  for (;;) {
    if (FeaturePcdGet (PcdSse42HvHwConsole)) {
      IoWrite8 (0x80, (UINT8)((Toggle & 1) ? 0xE0 : 0xE1));
      Toggle++;
    }
    for (Spin = 0; Spin < 50000000; Spin++) {
      CpuPause ();
    }
  }
}
