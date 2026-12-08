/** @file
  Host mock test for hw/bios/vtx_rom_read.c (VtxReadRom).

  WHAT THIS PROVES, AND WHAT IT DOES NOT
  --------------------------------------
  It proves the LADDER and the PROTOCOL against a mock platform:
    * rung 0 accepts only a candidate whose marker is where the marker belongs,
      and copies the image byte-for-byte;
    * when rung 0 cannot validate, rung 1 drives the ICH7 legacy SPI register
      sequence (SPIS/SPIC/SPIA/SPID), and the bytes it produces are identical to
      the mock flash contents;
    * the only memory writes the module ever issues are inside
      RCBA+0x3020..RCBA+0x3080, and the only opcode it ever puts in the SPID
      pre-op header is 0x03 (READ) - a mechanical proof of the read-only claim;
    * each failure mode returns its own named status: no chipset (RCBA zero or
      misaligned), SPI FCERR, SPI timeout, no validating candidate, buffer too
      small.

  It does NOT prove the silicon: the mock implements the register semantics from
  coreboot/u-boot, so a green run here means "the code does what the documents
  say", not "the ICH7 did".  That is why every failure refuses and why the first
  real execution is on the board (docs/ROM_SELF_ANALYSIS.md section 6).

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vtx_rom_read.h"

#define IMAGE_SIZE     0x100000u
#define RCBA_VALUE     0xFED1C000u
#define SPIBAR_VALUE   (RCBA_VALUE + 0x3020u)
#define SPIBAR_END     (SPIBAR_VALUE + 0x60u)

typedef struct {
  unsigned char  *Image;
  unsigned int   Size;
  int            AliasValid;
  unsigned int   AliasBase;
  unsigned int   Rcba;
  int            SpiError;
  int            SpiTimeout;
  unsigned int   SpiCycles;
  unsigned int   WritesTotal;
  unsigned int   WritesOutsideSpi;
  unsigned int   OpcodeViolations;
  unsigned short Spis;
  unsigned short Spic;
  unsigned int   Spia;
  unsigned char  Spid[64];
} MOCK;

static MOCK  gMock;
static int   gFailures;
static int   gChecks;

static void
Check (
  int          Condition,
  const char   *Message
  )
{
  gChecks++;
  if (!Condition) {
    gFailures++;
    printf ("FAIL  %s\n", Message);
  }
}

static unsigned int
Le32 (
  const unsigned char  *P
  )
{
  return (unsigned int)P[0] | ((unsigned int)P[1] << 8) |
         ((unsigned int)P[2] << 16) | ((unsigned int)P[3] << 24);
}

/* ------------------------------------------------------------------------- */
/* The mock platform                                                         */
/* ------------------------------------------------------------------------- */
static int
InSpi (
  unsigned int  Address,
  unsigned int  Length
  )
{
  return (gMock.Rcba != 0) && (Address >= SPIBAR_VALUE) &&
         ((Address + Length) <= SPIBAR_END);
}

static unsigned char *
MockImage (
  void
  )
{
  return gMock.Image;
}

static unsigned short
SpiRegister16 (
  unsigned int  Offset
  )
{
  switch (Offset) {
    case 0x00:
      return gMock.Spis;
    case 0x02:
      return gMock.Spic;
    default:
      return (unsigned short)(gMock.Spid[Offset - 0x08] |
                              ((unsigned short)gMock.Spid[Offset - 0x07] << 8));
  }
}

static unsigned int
SpiRegister32 (
  unsigned int  Offset
  )
{
  if (Offset == 0x04) {
    return gMock.Spia;
  }
  if ((Offset >= 0x08) && (Offset < 0x48)) {
    return Le32 (gMock.Spid + (Offset - 0x08));
  }
  return 0xFFFFFFFFu;
}

static unsigned char
MockPciRead8 (
  UINT8  Bus,
  UINT8  Device,
  UINT8  Function,
  UINT8  Register
  )
{
  (void)Bus;
  (void)Device;
  (void)Function;
  (void)Register;
  return 0xFF;
}

static unsigned int
MockPciRead32 (
  UINT8  Bus,
  UINT8  Device,
  UINT8  Function,
  UINT8  Register
  )
{
  (void)Bus;
  (void)Device;
  (void)Function;
  if (Register == 0xF0) {
    return gMock.Rcba;
  }
  if (Register == 0x00) {
    return 0x27B98086u;   /* ICH7 LPC: vendor 0x8086, device 0x27B9 */
  }
  return 0xFFFFFFFFu;
}

static unsigned short
MockMemRead16 (
  UINT32  Address
  )
{
  if (InSpi ((unsigned int)Address, 2)) {
    return SpiRegister16 ((unsigned int)Address - SPIBAR_VALUE);
  }
  return 0xFFFF;
}

static unsigned int
MockMemRead32 (
  UINT32  Address
  )
{
  if (gMock.AliasValid) {
    unsigned int  Offset;

    Offset = (unsigned int)Address - gMock.AliasBase;
    if (Offset < gMock.Size) {
      if ((Offset + 4) <= gMock.Size) {
        return Le32 (MockImage () + Offset);
      }
      return 0xFFFFFFFFu;
    }
  }
  if (InSpi ((unsigned int)Address, 4)) {
    return SpiRegister32 ((unsigned int)Address - SPIBAR_VALUE);
  }
  return 0xFFFFFFFFu;
}

/* Start an SPI cycle: the mock does what the ICH7 documentation says. */
static void
MockStartCycle (
  void
  )
{
  unsigned int   Address;
  unsigned int   Length;
  unsigned int   Index;

  Address = ((unsigned int)gMock.Spid[1] << 16) |
            ((unsigned int)gMock.Spid[2] << 8) |
            (unsigned int)gMock.Spid[3];
  Length = ((unsigned int)(gMock.Spic >> 8) & 0x3Fu) + 1u;

  if (gMock.Spid[0] != 0x03) {
    gMock.OpcodeViolations++;
  }
  gMock.SpiCycles++;

  if (gMock.SpiTimeout) {
    gMock.Spis |= 0x0001u;      /* SCIP stuck: the poll must time out */
    return;
  }
  if (gMock.SpiError || ((Address + Length) > gMock.Size)) {
    gMock.Spis |= 0x0008u;      /* FCERR */
    return;
  }
  for (Index = 0; Index < Length; Index++) {
    gMock.Spid[Index] = MockImage ()[Address + Index];
  }
  gMock.Spis |= 0x0004u;        /* CDS */
}

static void
MockMemWrite16 (
  UINT32  Address,
  UINT16  Value
  )
{
  unsigned int  Offset;

  gMock.WritesTotal++;
  if (!InSpi ((unsigned int)Address, 2)) {
    gMock.WritesOutsideSpi++;
    return;
  }
  Offset = (unsigned int)Address - SPIBAR_VALUE;
  switch (Offset) {
    case 0x00:
      gMock.Spis &= (unsigned short)~Value;   /* write-1-to-clear */
      break;
    case 0x02:
      gMock.Spic = Value;
      if ((Value & 0x0002u) != 0) {
        MockStartCycle ();
      }
      break;
    default:
      gMock.WritesOutsideSpi++;
      break;
  }
}

static void
MockMemWrite32 (
  UINT32  Address,
  UINT32  Value
  )
{
  unsigned int  Offset;

  gMock.WritesTotal++;
  if (!InSpi ((unsigned int)Address, 4)) {
    gMock.WritesOutsideSpi++;
    return;
  }
  Offset = (unsigned int)Address - SPIBAR_VALUE;
  if (Offset == 0x04) {
    gMock.Spia = Value;
    return;
  }
  if (Offset == 0x08) {
    gMock.Spid[0] = (unsigned char)(Value & 0xFF);
    gMock.Spid[1] = (unsigned char)((Value >> 8) & 0xFF);
    gMock.Spid[2] = (unsigned char)((Value >> 16) & 0xFF);
    gMock.Spid[3] = (unsigned char)((Value >> 24) & 0xFF);
    return;
  }
  gMock.WritesOutsideSpi++;
}

static void
MockIoWrite8 (
  UINT16  Port,
  UINT8   Value
  )
{
  (void)Port;
  (void)Value;
  gMock.WritesTotal++;
  gMock.WritesOutsideSpi++;
}

static unsigned char
MockIoRead8 (
  UINT16  Port
  )
{
  (void)Port;
  return 0xFF;
}

static const VTX_ROM_READ_IO  gIo = {
  MockPciRead8,
  MockPciRead32,
  MockMemRead16,
  MockMemRead32,
  MockMemWrite16,
  MockMemWrite32,
  MockIoWrite8,
  MockIoRead8
};

/* ------------------------------------------------------------------------- */
/* The image: a 1 MiB blob whose top carries the AMIBIOSC marker             */
/* ------------------------------------------------------------------------- */
static unsigned char *
MakeImage (
  void
  )
{
  unsigned char  *Image;
  unsigned int   Index;

  Image = (unsigned char *)malloc (IMAGE_SIZE);
  if (Image == NULL) {
    return NULL;
  }
  for (Index = 0; Index < IMAGE_SIZE; Index++) {
    Image[Index] = (unsigned char)((Index * 37u + 11u) & 0xFF);
  }
  memcpy (Image + IMAGE_SIZE - 0x16, "AMIBIOSC", 8);
  memcpy (Image + IMAGE_SIZE - 0x0E, "0800", 4);
  return Image;
}

static void
ResetMock (
  unsigned char  *Image
  )
{
  memset (&gMock, 0, sizeof (gMock));
  gMock.Image      = Image;
  gMock.Size       = IMAGE_SIZE;
  gMock.AliasBase  = 0x100000000ull - IMAGE_SIZE;
  gMock.Rcba       = RCBA_VALUE;
}

/* ------------------------------------------------------------------------- */
static void
TestRung0 (
  unsigned char  *Image,
  unsigned char  *Buffer
  )
{
  VTX_ROM_READ_RESULT  Result;
  unsigned int         Index;
  int                  Same;

  ResetMock (Image);
  gMock.AliasValid = 1;
  Check (VtxReadRom (&gIo, Buffer, IMAGE_SIZE, &Result), "rung 0: must succeed");
  Check (Result.Status == VTX_ROM_READ_OK, "rung 0: status OK");
  Check (Result.Rung == 0, "rung 0: the alias rung must be reported");
  Check (Result.RomSize == IMAGE_SIZE, "rung 0: size");
  Check (Result.FlashBase == 0xFFF00000u, "rung 0: base 4 GiB - 1 MiB");
  Check (gMock.WritesTotal == 0, "rung 0: must not write anything at all");

  Same = 1;
  for (Index = 0; Index < IMAGE_SIZE; Index++) {
    if (Buffer[Index] != Image[Index]) {
      Same = 0;
      break;
    }
  }
  Check (Same, "rung 0: the copy must be byte-identical");
  printf ("  rung 0: alias at 0x%08X, %u bytes, %u writes\n",
          Result.FlashBase, Result.RomSize, gMock.WritesTotal);
}

static void
TestRung1 (
  unsigned char  *Image,
  unsigned char  *Buffer
  )
{
  VTX_ROM_READ_RESULT  Result;
  unsigned int         Index;
  int                  Same;

  ResetMock (Image);
  gMock.AliasValid = 0;          /* the alias reads as 0xFF: no marker */
  Check (VtxReadRom (&gIo, Buffer, IMAGE_SIZE, &Result), "rung 1: must succeed");
  Check (Result.Status == VTX_ROM_READ_OK, "rung 1: status OK");
  Check (Result.Rung == 1, "rung 1: the SPI rung must be reported");
  Check (Result.RomSize == IMAGE_SIZE, "rung 1: size");
  Check (Result.SpiBar == SPIBAR_VALUE, "rung 1: SPIBAR = RCBA + 0x3020");
  Check (Result.PciVendorId == 0x8086, "rung 1: vendor id read");
  Check (Result.PciDeviceId == 0x27B9, "rung 1: device id read");

  Same = 1;
  for (Index = 0; Index < IMAGE_SIZE; Index++) {
    if (Buffer[Index] != Image[Index]) {
      Same = 0;
      break;
    }
  }
  Check (Same, "rung 1: the read must be byte-identical to the flash contents");
  Check (gMock.WritesOutsideSpi == 0,
         "rung 1: every register write must be inside RCBA+0x3020..+0x3080");
  Check (gMock.OpcodeViolations == 0,
         "rung 1: the SPI opcode must always be 0x03 (READ)");
  Check (gMock.SpiCycles == (1u + (IMAGE_SIZE / 64u)),
         "rung 1: one probe cycle plus one cycle per 64-byte block");
  printf ("  rung 1: %u cycles, %u register writes, all inside SPIBAR, all opcode 0x03\n",
          gMock.SpiCycles, gMock.WritesTotal);
}

static void
TestFailures (
  unsigned char  *Image,
  unsigned char  *Buffer
  )
{
  VTX_ROM_READ_RESULT  Result;

  ResetMock (Image);
  gMock.AliasValid = 0;
  gMock.SpiError   = 1;
  Check (!VtxReadRom (&gIo, Buffer, IMAGE_SIZE, &Result), "FCERR: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_SPI_ERROR, "FCERR: named status");
  Check (Result.Rung == 1, "FCERR: rung 1");
  printf ("  FCERR: %s\n", Result.Reason);

  ResetMock (Image);
  gMock.AliasValid = 0;
  gMock.SpiTimeout = 1;
  Check (!VtxReadRom (&gIo, Buffer, IMAGE_SIZE, &Result), "timeout: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_SPI_TIMEOUT, "timeout: named status");
  printf ("  timeout: %s\n", Result.Reason);

  ResetMock (Image);
  gMock.AliasValid = 0;
  gMock.Rcba       = 0;
  Check (!VtxReadRom (&gIo, Buffer, IMAGE_SIZE, &Result), "no chipset: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_NO_CHIPSET, "no chipset: named status");
  Check (gMock.WritesTotal == 0, "no chipset: must not write anything");
  printf ("  no chipset: %s\n", Result.Reason);

  ResetMock (Image);
  gMock.AliasValid = 0;
  gMock.Rcba       = 0x12345;   /* not 16 KiB aligned */
  Check (!VtxReadRom (&gIo, Buffer, IMAGE_SIZE, &Result), "misaligned RCBA: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_NO_CHIPSET, "misaligned RCBA: named status");
  Check (gMock.WritesTotal == 0, "misaligned RCBA: must not write anything");

  ResetMock (Image);
  gMock.AliasValid = 0;
  memset (gMock.Image + IMAGE_SIZE - 0x16, 0, 0x16);
  memset (gMock.Image + IMAGE_SIZE - 16, 0, 16);
  Check (!VtxReadRom (&gIo, Buffer, IMAGE_SIZE, &Result), "no marker: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_RUNG1, "no marker: named status");
  printf ("  no marker: %s\n", Result.Reason);

  ResetMock (Image);
  gMock.AliasValid = 1;
  Check (!VtxReadRom (&gIo, Buffer, 0x1000, &Result), "small buffer: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_BUFFER, "small buffer: named status");
}

int
main (
  void
  )
{
  unsigned char  *Image;
  unsigned char  *Buffer;

  Image  = MakeImage ();
  Buffer = (unsigned char *)malloc (IMAGE_SIZE);
  if ((Image == NULL) || (Buffer == NULL)) {
    printf ("FAIL  out of memory\n");
    return 1;
  }

  printf ("vtx_rom_read mock test (the mock implements the documented register protocol)\n");
  TestRung0 (Image, Buffer);
  TestRung1 (Image, Buffer);
  TestFailures (Image, Buffer);

  free (Image);
  free (Buffer);
  printf ("%d checks, %d failure(s)\n", gChecks, gFailures);
  return (gFailures == 0) ? 0 : 1;
}
