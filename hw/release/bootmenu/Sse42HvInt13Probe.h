/** @file
  Live BIOS INT 13h drive probe for the boot manager's [D] screen.

  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef SSE42HV_INT13_PROBE_H_
#define SSE42HV_INT13_PROBE_H_

#include <Uefi.h>

typedef struct {
  UINT8   Drive;
  BOOLEAN TypeKnown;          ///< AH=15h returned CF=0
  UINT8   Type;               ///< AH=15h AH (00 none, 01 floppy, 03 fixed, 04 removable)
  BOOLEAN EddAnswered;        ///< AH=41h returned CF=0
  BOOLEAN EddSignature;       ///< AH=41h returned BX=AA55
  UINT8   EddVersion;         ///< AH=41h AH (0x30 = EDD 3.0)
  BOOLEAN Extended;           ///< AH=41h CX bit 0: AH=42h/43h supported
  BOOLEAN ParamsTried;        ///< AH=48h was attempted (EDD extended only)
  BOOLEAN ParamsOk;           ///< AH=48h returned a self-consistent geometry
  UINT8   ParamsStatus;       ///< AH=48h AH on failure
  UINT16  ParamsSizeUsed;     ///< 0x42 (EDD 3.0) or 0x1A (EDD 1.1 retry)
  UINT64  SectorCount;
  UINT32  SectorSize;
  BOOLEAN GeomOk;             ///< AH=08h returned a usable geometry
  UINT8   GeomStatus;         ///< AH=08h AH on failure
  UINT16  Cylinders;
  UINT8   Heads;
  UINT8   Sectors;
  UINT8   ReadKind;           ///< 0 none, 0x42 EDD, 0x02 CHS
  UINT8   ReadStatus;         ///< INT 13h AH on failure
  UINT8   FirstBytes[4];      ///< first four bytes of LBA 0 when the read worked
  //
  // EDD 3.0 device path (AH=48h, buffer 0x42): the BIOS's physical identity of
  // the device behind this drive number.  MediaHash is FNV-1a over the path
  // bytes; 0 means the BIOS did not answer a usable path.
  //
  UINT64  MediaHash;
  UINT8   MediaPathLength;
  UINT8   MediaPathFlags;
  //
  // Re-enumeration half: a BIOS's legacy-USB INT13 handler is normally
  // installed once at POST.  The probe resets/recalibrates only the drives
  // that were NOT readable in the first pass (the boot volume is never reset),
  // then reads LBA 0 again on every drive.  If a reset makes a previously
  // unreadable drive readable, this firmware re-scans; if the readable set is
  // identical, it does not.
  //
  BOOLEAN ResetIssued;
  UINT8   ResetStatus;        ///< first non-zero INT 13h AH seen while resetting
  UINT8   AfterKind;          ///< 0 none, 0x42, 0x02
  UINT8   AfterStatus;        ///< INT 13h AH on the second read's failure
  UINT8   AfterFirstBytes[4];
} INT13_PROBE_DRIVE;

VOID                    Int13ProbeRun (VOID);
VOID                    Int13ProbeReenumerate (VOID);
BOOLEAN                 Int13ProbeDone (VOID);
BOOLEAN                 Int13ProbeReenumerated (VOID);
UINTN                   Int13ProbeCount (VOID);
UINTN                   Int13ProbeCallCount (VOID);
UINT64                  Int13ProbeMediaHash (IN UINT8 Drive);
UINT8                   Int13ProbeMediaPathLength (IN UINT8 Drive);
CONST INT13_PROBE_DRIVE *Int13ProbeAt (IN UINTN Index);
CONST CHAR8             *Int13ProbeStatus (VOID);
BOOLEAN                 Int13ProbeResetChanged (VOID);
VOID                    Int13ProbeReadableText (
                          IN  BOOLEAN  After,
                          OUT CHAR8    *Text,
                          IN  UINTN    Size
                          );

#endif
