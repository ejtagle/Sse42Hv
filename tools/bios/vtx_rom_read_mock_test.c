/** @file
  Host mock test for hw/bios/vtx_rom_read.c (VtxReadRom).

  WHAT THIS PROVES, AND WHAT IT DOES NOT
  --------------------------------------
  It proves the LADDER, the DETECTION and the REGISTER PROTOCOLS against four
  synthetic platforms:
    * rung 0 accepts only a candidate whose marker is where the marker belongs,
      and copies the image byte-for-byte;
    * an unknown chipset refuses with both PCI IDs in Result->Detail and issues
      no MMIO write at all;
    * rung 1 (ICH7) selects the OPMENU slot that actually contains 0x03, puts
      the address in SPIA, puts the count in SPIC, reads SPID, and the only
      opcode the mock controller ever executes is 0x03 (READ).  The mock starts
      from the ICH7 reset table (0x03 at slot 2, from Bochs patch 0009) and has
      a second case that moves 0x03 to slot 5, so a hard-coded slot cannot pass
      both runs;
    * rung 2 (AMD) drives the legacy 8-byte FIFO at the BAR from config 0xA0 and
      never writes the 32-bit SPI_Cntrl0 register (bits 22/23 are clear-once);
    * rung 3 (nVidia) bit-bangs the GPIO register at SMBus BAR+0x530, with the
      REQUEST/GRANT handshake, and every byte it emits starts with 0x03;
    * the mock flash-size probe succeeds at 1 MiB on AMD after trying 512 KiB,
      and at 2 MiB on nVidia after trying 512 KiB and 1 MiB, which proves the
      size question is answered by structure and not by a register;
    * each failure mode returns its own named status: no chipset, bad BAR,
      disabled controller, missing SMBus, LPC boot strap, no bus grant, timeout,
      controller error, no image, small buffer.

  WHAT IT DOES NOT PROVE
  ----------------------
  The silicon.  The mock implements the register semantics from flashrom and
  coreboot, so a green run here means "the code does what those sources say",
  not "the SB700 did".  Bochs has no SB600/MCP SPI model, so the first real
  execution of rungs 2 and 3 is on the board (docs/SPI_ROM_BACKENDS.md
  section 5).

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vtx_rom_read.h"

#define MAX_IMAGE   0x400000u
#define MAX_BUFFER  0x400000u

#define INTEL_RCBA  0xFED1C000u
#define INTEL_SPIBAR (INTEL_RCBA + 0x3020u)
#define AMD_BAR     0xFEC00000u
#define NV_BAR      0xFEBF0000u
#define NV_ISA_DEV  1u
#define NV_SMB_DEV  1u
#define NV_ISA_ID   0x03E0u
#define NV_SMB_ID   0x03EBu

typedef enum {
  MODE_UNKNOWN = 0,
  MODE_INTEL,
  MODE_AMD,
  MODE_NV
} MOCK_MODE;

typedef struct {
  unsigned char  *Image;
  unsigned int   Size;
  int            AliasValid;
  unsigned int   AliasBase;
  unsigned int   WritesTotal;
  unsigned int   WritesOutside;
  unsigned int   ForbiddenWrites;
  unsigned int   OpcodeViolations;
  unsigned int   Cycles;
  MOCK_MODE      Mode;

  /* Intel ICH7 */
  unsigned int   Rcba;
  unsigned short Spis;
  unsigned short Spic;
  unsigned int   Spia;
  unsigned char  Spid[64];
  unsigned char  OpMenu[8];
  int            IntelFcerr;
  int            IntelStuck;

  /* AMD SB */
  unsigned int   AmdBar;
  unsigned int   AmdCtrl0;
  unsigned int   AmdControl;
  unsigned char  AmdRw;
  unsigned char  AmdOpcode;
  unsigned char  AmdFifo[8];
  unsigned int   AmdPtr;
  unsigned int   AmdRevision;
  unsigned int   AmdConfigA0;
  unsigned char  AmdMuxAb;
  unsigned char  AmdMux83;
  unsigned char  AmdMuxA7;
  int            AmdTimeout;
  int            AmdBadPointer;
  int            AmdNoSmbus;
  unsigned short AmdDeviceId;

  /* nVidia MCP */
  unsigned int   NvBar;
  unsigned char  NvStrap;
  unsigned char  NvGpio;
  unsigned int   NvGrant;
  int            NvCs;
  int            NvSck;
  int            NvOpcodeOk;
  unsigned int   NvBitIndex;
  unsigned int   NvCmdShift;
  unsigned int   NvCmdIndex;
  unsigned int   NvAddr;
  int            NvNoGrant;
  int            NvNoSmbus;
  unsigned short NvSmbusDeviceId;
  unsigned short NvIsaDeviceId;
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
/* PCI config                                                                 */
/* ------------------------------------------------------------------------- */
static unsigned int
MockPciRead32 (
  UINT8  Bus,
  UINT8  Device,
  UINT8  Function,
  UINT8  Register
  )
{
  if (Bus != 0) {
    return 0xFFFFFFFFu;
  }
  switch (gMock.Mode) {
    case MODE_INTEL:
      if ((Device == 0x1F) && (Function == 0)) {
        if (Register == 0x00) {
          return 0x27B98086u;   /* ICH7M: vendor 0x8086, device 0x27B9 */
        }
        if (Register == 0xF0) {
          return gMock.Rcba;
        }
      }
      return 0xFFFFFFFFu;

    case MODE_AMD:
      if ((Device == 0x1F) && (Function == 0)) {
        return 0xFFFFFFFFu;
      }
      if ((Device == 0x14) && (Function == 3)) {
        if (Register == 0x00) {
          return (unsigned int)gMock.AmdDeviceId << 16 | 0x1002u;
        }
        if (Register == 0xA0) {
          return gMock.AmdConfigA0;
        }
      }
      if ((Device == 0x14) && (Function == 0)) {
        if (Register == 0x00) {
          return gMock.AmdNoSmbus ? 0xFFFFFFFFu : 0x43851002u;
        }
      }
      return 0xFFFFFFFFu;

    case MODE_NV:
      if ((Device == 0x1F) && (Function == 0)) {
        return 0xFFFFFFFFu;
      }
      if ((Device == 0x14) && (Function == 3)) {
        return 0xFFFFFFFFu;
      }
      if ((Device == NV_ISA_DEV) && (Function == 0)) {
        if (Register == 0x00) {
          return (unsigned int)gMock.NvIsaDeviceId << 16 | 0x10DEu;
        }
      }
      if ((Device == NV_SMB_DEV) && (Function == 1)) {
        if (gMock.NvNoSmbus) {
          return 0xFFFFFFFFu;
        }
        if (Register == 0x00) {
          return (unsigned int)gMock.NvSmbusDeviceId << 16 | 0x10DEu;
        }
        if (Register == 0x08) {
          return 0x0C050010u;   /* class 0x0C05 (SMBus), revision 0x10 */
        }
        if (Register == 0x74) {
          return gMock.NvBar | 0x0004u;   /* low bits are BAR flags */
        }
      }
      return 0xFFFFFFFFu;

    case MODE_UNKNOWN:
    default:
      if ((Device == 0x1F) && (Function == 0) && (Register == 0x00)) {
        return 0x29188086u;     /* ICH9: a real Intel LPC, not ICH7 */
      }
      return 0xFFFFFFFFu;
  }
}

static unsigned char
MockPciRead8 (
  UINT8  Bus,
  UINT8  Device,
  UINT8  Function,
  UINT8  Register
  )
{
  if (Bus != 0) {
    return 0xFF;
  }
  if (gMock.Mode == MODE_AMD) {
    if ((Device == 0x14) && (Function == 0)) {
      if (Register == 0x08) {
        return (unsigned char)gMock.AmdRevision;
      }
      if (Register == 0xAB) {
        return gMock.AmdMuxAb;
      }
      if (Register == 0x83) {
        return gMock.AmdMux83;
      }
      if (Register == 0xA7) {
        return gMock.AmdMuxA7;
      }
    }
  }
  if (gMock.Mode == MODE_NV) {
    if ((Device == NV_ISA_DEV) && (Function == 0) && (Register == 0x8A)) {
      return gMock.NvStrap;
    }
  }
  return 0xFF;
}

/* ------------------------------------------------------------------------- */
/* MMIO reads                                                                 */
/* ------------------------------------------------------------------------- */
static int
IntelInBar (
  unsigned int  Address,
  unsigned int  Length
  )
{
  return (gMock.Mode == MODE_INTEL) && (Address >= INTEL_SPIBAR) &&
         ((Address + Length) <= (INTEL_SPIBAR + 0x60u));
}

static unsigned int
MockMemRead32 (
  UINT32  Address
  )
{
  unsigned int  Offset;

  if (gMock.AliasValid) {
    Offset = (unsigned int)Address - gMock.AliasBase;
    if ((Offset + 4u) <= gMock.Size) {
      return Le32 (gMock.Image + Offset);
    }
    if (Offset < gMock.Size) {
      return 0xFFFFFFFFu;
    }
  }

  if (IntelInBar ((unsigned int)Address, 4)) {
    Offset = (unsigned int)Address - INTEL_SPIBAR;
    if (Offset == 0x04) {
      return gMock.Spia;
    }
    if ((Offset >= 0x08) && (Offset < 0x48)) {
      return Le32 (gMock.Spid + (Offset - 0x08));
    }
    if (Offset == 0x58) {
      return Le32 (gMock.OpMenu);
    }
    if (Offset == 0x5C) {
      return Le32 (gMock.OpMenu + 4);
    }
    return 0xFFFFFFFFu;
  }

  if ((gMock.Mode == MODE_AMD) && ((unsigned int)Address == gMock.AmdBar)) {
    return gMock.AmdCtrl0 | (gMock.AmdControl & 1u);
  }

  return 0xFFFFFFFFu;
}

static unsigned short
MockMemRead16 (
  UINT32  Address
  )
{
  unsigned int  Offset;

  if (IntelInBar ((unsigned int)Address, 2)) {
    Offset = (unsigned int)Address - INTEL_SPIBAR;
    if (Offset == 0x00) {
      return gMock.Spis;
    }
    if (Offset == 0x02) {
      return gMock.Spic;
    }
    return 0xFFFFu;
  }
  if ((gMock.Mode == MODE_NV) && ((unsigned int)Address == (gMock.NvBar + 0x530u))) {
    return (unsigned short)((gMock.NvGrant ? 0x0100u : 0u) |
                            (gMock.NvGpio & 0xEFu));
  }
  return 0xFFFFu;
}

static unsigned char
MockMemRead8 (
  UINT32  Address
  )
{
  unsigned int  Offset;

  if (gMock.Mode == MODE_AMD) {
    Offset = (unsigned int)Address - gMock.AmdBar;
    if (Offset < 0x20u) {
      switch (Offset) {
        case 0x01:
          return gMock.AmdRw;
        case 0x02:
          return (unsigned char)(gMock.AmdControl & 0x01u);
        case 0x0C:
          {
            unsigned char  Value;

            Value = gMock.AmdFifo[gMock.AmdPtr & 0x07u];
            gMock.AmdPtr = (gMock.AmdPtr + 1u) & 0x07u;
            return Value;
          }
        case 0x0D:
          return (unsigned char)((gMock.AmdPtr & 0x07u) | 0x30u);
        default:
          return 0xFF;
      }
    }
  }

  if ((gMock.Mode == MODE_NV) && ((unsigned int)Address == (gMock.NvBar + 0x530u))) {
    unsigned char  Miso;
    unsigned int   DataBit;
    unsigned int   ByteIndex;
    unsigned int   BitPos;
    unsigned int   Value;

    Miso = 0;
    if (gMock.NvCs && (gMock.NvGpio & 0x04u) && gMock.NvOpcodeOk &&
        (gMock.NvBitIndex >= 33u))
    {
      DataBit   = gMock.NvBitIndex - 33u;
      ByteIndex = DataBit / 8u;
      BitPos    = 7u - (DataBit % 8u);
      if ((gMock.NvAddr + ByteIndex) < gMock.Size) {
        Value = gMock.Image[gMock.NvAddr + ByteIndex];
        Miso  = (unsigned char)((Value >> BitPos) & 1u);
      } else {
        Miso = 1;
      }
    }
    return (unsigned char)((gMock.NvGpio & 0xEFu) | (Miso << 4));
  }

  return 0xFF;
}

/* ------------------------------------------------------------------------- */
/* Intel ICH7 model                                                           */
/* ------------------------------------------------------------------------- */
static void
IntelRunCycle (
  void
  )
{
  unsigned int   Index;
  unsigned int   Length;
  unsigned int   Opcode;
  unsigned int   OpcodeIndex;
  unsigned int   Address;

  if ((gMock.Spic & 0x0002u) == 0) {
    return;
  }
  gMock.Cycles++;
  OpcodeIndex = (gMock.Spic >> 4) & 0x07u;
  Opcode      = gMock.OpMenu[OpcodeIndex];
  Address     = gMock.Spia & 0x00FFFFFFu;
  Length      = ((gMock.Spic >> 8) & 0x3Fu) + 1u;

  if (gMock.IntelStuck) {
    gMock.Spis |= 0x0001u;      /* SCIP never clears */
    return;
  }
  if (Opcode != 0x03u) {
    gMock.OpcodeViolations++;
    gMock.Spis |= 0x0008u;      /* FCERR */
    return;
  }
  if (gMock.IntelFcerr || ((gMock.Spic & 0x4000u) == 0) ||
      ((Address + Length) > gMock.Size))
  {
    gMock.Spis |= 0x0008u;      /* FCERR */
    return;
  }
  for (Index = 0; Index < Length; Index++) {
    gMock.Spid[Index] = gMock.Image[Address + Index];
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
  if (IntelInBar ((unsigned int)Address, 2)) {
    Offset = (unsigned int)Address - INTEL_SPIBAR;
    if (Offset == 0x00) {
      gMock.Spis = (unsigned short)(gMock.Spis & (unsigned short)~Value);
      return;
    }
    if (Offset == 0x02) {
      gMock.Spic = Value;
      IntelRunCycle ();
      return;
    }
    gMock.ForbiddenWrites++;
    return;
  }
  gMock.WritesOutside++;
}

static void
MockMemWrite32 (
  UINT32  Address,
  UINT32  Value
  )
{
  unsigned int  Offset;
  unsigned int  Index;

  gMock.WritesTotal++;
  if (IntelInBar ((unsigned int)Address, 4)) {
    Offset = (unsigned int)Address - INTEL_SPIBAR;
    if (Offset == 0x04) {
      gMock.Spia = Value;
      return;
    }
    if ((Offset >= 0x08) && (Offset < 0x48)) {
      for (Index = 0; Index < 4; Index++) {
        gMock.Spid[Offset - 0x08 + Index] = (unsigned char)((Value >> (8 * Index)) & 0xFFu);
      }
      return;
    }
    /* OPMENU, BBAR, PREOP, OPTYPE, PBR* are configuration, not data. */
    gMock.ForbiddenWrites++;
    return;
  }
  gMock.WritesOutside++;
}

/* ------------------------------------------------------------------------- */
/* AMD SB model                                                               */
/* ------------------------------------------------------------------------- */
static void
AmdExecute (
  void
  )
{
  unsigned int   Address;
  unsigned int   Index;
  unsigned int   Length;
  unsigned int   TxCount;

  if ((gMock.AmdControl & 1u) == 0) {
    return;
  }
  gMock.Cycles++;
  Length  = ((unsigned int)gMock.AmdRw >> 4) & 0x0Fu;
  TxCount = (unsigned int)gMock.AmdRw & 0x0Fu;

  if (gMock.AmdTimeout) {
    return;                     /* ExecuteOpCode stays 1: the poll must time out */
  }
  if ((gMock.AmdOpcode != 0x03u) || (TxCount != 3u) ||
      (Length == 0) || (Length > 8u))
  {
    gMock.OpcodeViolations++;
    gMock.AmdControl = 0;
    gMock.AmdPtr     = 0;
    return;
  }

  Address = ((unsigned int)gMock.AmdFifo[0] << 16) |
            ((unsigned int)gMock.AmdFifo[1] << 8) |
            (unsigned int)gMock.AmdFifo[2];
  for (Index = 0; Index < Length; Index++) {
    if ((Address + Index) < gMock.Size) {
      gMock.AmdFifo[(3u + Index) & 0x07u] = gMock.Image[Address + Index];
    } else {
      gMock.AmdFifo[(3u + Index) & 0x07u] = 0xFF;
    }
  }
  gMock.AmdPtr     = (3u + Length) & 0x07u;
  gMock.AmdControl = 0;
  if (gMock.AmdBadPointer) {
    gMock.AmdPtr = (gMock.AmdPtr + 1u) & 0x07u;
  }
}

static void
MockMemWrite8 (
  UINT32  Address,
  UINT8   Value
  )
{
  unsigned int  Offset;

  gMock.WritesTotal++;
  if (gMock.Mode == MODE_AMD) {
    Offset = (unsigned int)Address - gMock.AmdBar;
    if (Offset < 0x20u) {
      switch (Offset) {
        case 0x00:
          gMock.AmdOpcode = Value;
          if (Value != 0x03u) {
            gMock.OpcodeViolations++;
          }
          return;
        case 0x01:
          gMock.AmdRw = Value;
          return;
        case 0x02:
          if ((Value & 0x10u) != 0) {
            gMock.AmdPtr = 0;
          }
          if ((Value & 0x01u) != 0) {
            gMock.AmdControl = 1;
            AmdExecute ();
          }
          return;
        case 0x0C:
          gMock.AmdFifo[gMock.AmdPtr & 0x07u] = Value;
          gMock.AmdPtr = (gMock.AmdPtr + 1u) & 0x07u;
          return;
        default:
          return;
      }
    }
  }

  if ((gMock.Mode == MODE_NV) && ((unsigned int)Address == (gMock.NvBar + 0x530u))) {
    unsigned int  Previous;
    int           NewCs;
    int           NewSck;

    Previous = gMock.NvGpio;
    NewCs    = (Value & 0x02u) ? 1 : 0;
    NewSck   = (Value & 0x04u) ? 1 : 0;

    if ((Value & 0x01u) != 0) {
      gMock.NvGrant = gMock.NvNoGrant ? 0u : 1u;
    } else {
      gMock.NvGrant = 0;
    }

    if (!NewCs && (Previous & 0x02u)) {
      /* falling CS#: a new transaction */
      gMock.NvCs        = 1;
      gMock.NvBitIndex  = 0;
      gMock.NvCmdShift  = 0;
      gMock.NvCmdIndex  = 0;
      gMock.NvAddr      = 0;
      gMock.NvOpcodeOk  = 0;
      gMock.NvSck       = 0;
    } else if (NewCs && !(Previous & 0x02u)) {
      /* rising CS#: end of transaction */
      gMock.NvCs = 0;
      gMock.Cycles++;
    }

    if (NewSck && !(Previous & 0x04u) && gMock.NvCs) {
      if (gMock.NvBitIndex < 32u) {
        gMock.NvCmdShift = (gMock.NvCmdShift << 1) | ((Value >> 3) & 1u);
        gMock.NvBitIndex++;
        if ((gMock.NvBitIndex & 7u) == 0) {
          unsigned int  Byte;

          Byte = gMock.NvCmdShift & 0xFFu;
          if (gMock.NvCmdIndex == 0) {
            gMock.NvAddr = 0;
            if (Byte == 0x03u) {
              gMock.NvOpcodeOk = 1;
            } else {
              gMock.OpcodeViolations++;
            }
          } else if (gMock.NvCmdIndex <= 3) {
            gMock.NvAddr = (gMock.NvAddr << 8) | Byte;
          }
          gMock.NvCmdIndex++;
        }
      } else {
        gMock.NvBitIndex++;
      }
    }
    gMock.NvSck  = NewSck;
    gMock.NvGpio = (unsigned char)(Value & 0xEFu);
    return;
  }

  gMock.WritesOutside++;
}

/* ------------------------------------------------------------------------- */
/* The IO table                                                               */
/* ------------------------------------------------------------------------- */
static VOID
MockIoWrite8 (
  UINT16  Port,
  UINT8   Value
  )
{
  (void)Port;
  (void)Value;
  gMock.WritesTotal++;
  gMock.WritesOutside++;
}

static UINT8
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
  MockIoRead8,
  MockMemRead8,
  MockMemWrite8
};

/* ------------------------------------------------------------------------- */
/* Images, reset and helpers                                                  */
/* ------------------------------------------------------------------------- */
static unsigned char *
MakeImage (
  unsigned int  Size
  )
{
  unsigned char  *Image;
  unsigned int   Index;

  Image = (unsigned char *)malloc (Size);
  if (Image == NULL) {
    return NULL;
  }
  for (Index = 0; Index < Size; Index++) {
    Image[Index] = (unsigned char)((Index * 37u + 11u + (Index >> 9)) & 0xFF);
  }
  memcpy (Image + Size - 0x16, "AMIBIOSC", 8);
  memcpy (Image + Size - 0x0E, "0800", 4);
  return Image;
}

static void
ResetMock (
  MOCK_MODE      Mode,
  unsigned char  *Image,
  unsigned int   Size
  )
{
  static const unsigned char  DefaultOpMenu[8] = {
    0x01, 0x02, 0x03, 0x05, 0x20, 0x9F, 0xD8, 0x0B
  };

  memset (&gMock, 0, sizeof (gMock));
  gMock.Mode          = Mode;
  gMock.Image         = Image;
  gMock.Size          = Size;
  gMock.AliasBase     = (unsigned int)(0x100000000ull - (unsigned long long)Size);
  gMock.Rcba          = INTEL_RCBA;
  gMock.AmdBar        = AMD_BAR;
  gMock.AmdCtrl0      = (1u << 22) | (1u << 23);
  gMock.AmdRevision   = 0x40;         /* SB8xx */
  gMock.AmdDeviceId   = 0x439D;
  gMock.AmdConfigA0   = AMD_BAR | 0x02u;   /* SpiRomEnable (config 0xA0 bit 1) */
  gMock.NvBar         = NV_BAR;
  gMock.NvStrap       = 0x40;         /* ISA 0x8a bits 6:5 = 0b10: SPI */
  gMock.NvGpio        = 0x02;         /* CS# deasserted */
  gMock.NvIsaDeviceId = NV_ISA_ID;
  gMock.NvSmbusDeviceId = NV_SMB_ID;
  memcpy (gMock.OpMenu, DefaultOpMenu, sizeof (gMock.OpMenu));
}

static void
CheckBytes (
  const unsigned char  *Buffer,
  const unsigned char  *Image,
  unsigned int         Size,
  const char           *Message
  )
{
  unsigned int  Index;

  for (Index = 0; Index < Size; Index++) {
    if (Buffer[Index] != Image[Index]) {
      Check (0, Message);
      return;
    }
  }
  Check (1, Message);
}

/* ------------------------------------------------------------------------- */
/* Tests                                                                      */
/* ------------------------------------------------------------------------- */
static void
TestRung0 (
  unsigned char  *Image,
  unsigned int   Size,
  unsigned char  *Buffer
  )
{
  VTX_ROM_READ_RESULT  Result;

  ResetMock (MODE_INTEL, Image, Size);
  gMock.AliasValid = 1;
  Check (VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "rung 0: must succeed");
  Check (Result.Status == VTX_ROM_READ_OK, "rung 0: status OK");
  Check (Result.Rung == 0, "rung 0: the alias rung must be reported");
  Check (Result.RomSize == Size, "rung 0: size");
  Check (Result.FlashBase == 0xFFF00000u, "rung 0: base 4 GiB - 1 MiB");
  Check (Result.SizesTried == VTX_ROM_READ_SIZE_1M, "rung 0: only 1 MiB probed");
  Check (gMock.WritesTotal == 0, "rung 0: must not write anything at all");
  CheckBytes (Buffer, Image, Size, "rung 0: the copy must be byte-identical");
  printf ("  rung 0: alias at 0x%08X, %u bytes, %u writes\n",
          Result.FlashBase, Result.RomSize, gMock.WritesTotal);
}

static void
TestIntel (
  unsigned char  *Image,
  unsigned int   Size,
  unsigned char  *Buffer
  )
{
  VTX_ROM_READ_RESULT  Result;

  ResetMock (MODE_INTEL, Image, Size);
  Check (VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "rung 1: must succeed");
  Check (Result.Status == VTX_ROM_READ_OK, "rung 1: status OK");
  Check (Result.Rung == 1, "rung 1: the ICH7 rung must be reported");
  Check (Result.RomSize == Size, "rung 1: size");
  Check (Result.SpiBar == INTEL_SPIBAR, "rung 1: SPIBAR = RCBA + 0x3020");
  Check (Result.PciVendorId == 0x8086, "rung 1: vendor id");
  Check (Result.PciDeviceId == 0x27B9, "rung 1: device id");
  Check (Result.SpiCycles == (1u + (Size / 64u)),
         "rung 1: one probe cycle plus one cycle per 64-byte block");
  CheckBytes (Buffer, Image, Size, "rung 1: the read must be byte-identical");
  Check (gMock.WritesOutside == 0,
         "rung 1: every register write inside RCBA+0x3020..+0x3080");
  Check (gMock.ForbiddenWrites == 0,
         "rung 1: no write to OPMENU/BBAR/PREOP/OPTYPE/PBR");
  Check (gMock.OpcodeViolations == 0,
         "rung 1: the opcode executed must be 0x03 from the OPMENU slot");
  Check (strstr (Result.Detail, "opmenu#2") != NULL,
         "rung 1: the reset OPMENU slot 2 holds 0x03");
  printf ("  rung 1: %u cycles, %u register writes, %u forbidden, opcode 0x03 only\n",
          gMock.Cycles, gMock.WritesTotal, gMock.ForbiddenWrites);
}

/**
  Move 0x03 out of the reset slot (2) into slot 5 and put a non-READ byte where
  the reset table had it.  The reader must still find READ by value and report
  the slot it used; a hard-coded slot 2 would now execute 0xAA, which the mock
  counts as an opcode violation and fails with FCERR.
**/
static void
TestIntelOpMenuMoved (
  unsigned char  *Image,
  unsigned int   Size,
  unsigned char  *Buffer
  )
{
  VTX_ROM_READ_RESULT  Result;

  ResetMock (MODE_INTEL, Image, Size);
  memset (gMock.OpMenu, 0xAA, sizeof (gMock.OpMenu));
  gMock.OpMenu[5] = 0x03;
  Check (VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result),
         "moved OPMENU: must still succeed");
  Check (Result.Rung == 1, "moved OPMENU: rung 1");
  Check (strstr (Result.Detail, "opmenu#5") != NULL,
         "moved OPMENU: the reader found 0x03 in slot 5");
  Check (gMock.OpcodeViolations == 0,
         "moved OPMENU: the executed opcode is still 0x03");
  CheckBytes (Buffer, Image, Size, "moved OPMENU: byte-identical");
}

static void
TestAmd (
  unsigned char  *Image,
  unsigned int   Size,
  unsigned char  *Buffer
  )
{
  VTX_ROM_READ_RESULT  Result;

  ResetMock (MODE_AMD, Image, Size);
  Check (VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "rung 2: must succeed");
  Check (Result.Status == VTX_ROM_READ_OK, "rung 2: status OK");
  Check (Result.Rung == 2, "rung 2: the AMD rung must be reported");
  Check (Result.RomSize == Size, "rung 2: size");
  Check (Result.PciBar == AMD_BAR, "rung 2: BAR from config 0xA0, masked");
  Check (Result.PciVendorId == 0x1002, "rung 2: AMD vendor id");
  Check (Result.PciDeviceId == 0x439D, "rung 2: SB7xx/8xx LPC id");
  Check (Result.SizesTried == (VTX_ROM_READ_SIZE_512K | VTX_ROM_READ_SIZE_1M),
         "rung 2: 512 KiB probed first, then 1 MiB");
  Check (Result.SpiCycles == (4u + (Size / 8u)),
         "rung 2: 4 probe cycles (32 bytes / 8) plus one cycle per 8-byte block");
  CheckBytes (Buffer, Image, Size, "rung 2: the read must be byte-identical");
  Check (gMock.WritesOutside == 0,
         "rung 2: every register write inside the AMD BAR");
  Check (gMock.ForbiddenWrites == 0,
         "rung 2: no 32-bit write to SPI_Cntrl0 and no write to a protection register");
  Check (gMock.OpcodeViolations == 0,
         "rung 2: the opcode written must be 0x03");
  Check (strstr (Result.Detail, "SB8xx") != NULL,
         "rung 2: SMBus revision 0x40 decodes as SB8xx");
  printf ("  rung 2: %u cycles, %u register writes, tried 512K then 1M\n",
          gMock.Cycles, gMock.WritesTotal);
}

static void
TestNv (
  unsigned char  *Image,
  unsigned int   Size,
  unsigned char  *Buffer
  )
{
  VTX_ROM_READ_RESULT  Result;

  ResetMock (MODE_NV, Image, Size);
  Check (VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "rung 3: must succeed");
  Check (Result.Status == VTX_ROM_READ_OK, "rung 3: status OK");
  Check (Result.Rung == 3, "rung 3: the nVidia rung must be reported");
  Check (Result.RomSize == Size, "rung 3: size");
  Check (Result.PciVendorId == 0x10DE, "rung 3: nVidia ISA vendor id");
  Check (Result.PciDeviceId == NV_ISA_ID, "rung 3: MCP61 ISA id");
  Check (Result.BarDeviceId == NV_SMB_ID, "rung 3: MCP61 SMBus id");
  Check (Result.PciBar == NV_BAR, "rung 3: BAR from SMBus config 0x74, masked");
  Check (Result.SizesTried == (VTX_ROM_READ_SIZE_512K |
                               VTX_ROM_READ_SIZE_1M |
                               VTX_ROM_READ_SIZE_2M),
         "rung 3: 512 KiB and 1 MiB probed first, then 2 MiB");
  Check (Result.SpiCycles == (1u + (Size / 4096u)),
         "rung 3: one probe block plus one 4 KiB block per 4 KiB");
  CheckBytes (Buffer, Image, Size, "rung 3: the read must be byte-identical");
  Check (gMock.WritesOutside == 0,
         "rung 3: every register write is the GPIO byte at SMBus BAR+0x530");
  Check (gMock.OpcodeViolations == 0,
         "rung 3: the first byte of every transaction must be 0x03");
  printf ("  rung 3: %u transactions, %u register writes, tried 512K, 1M, 2M\n",
          gMock.Cycles, gMock.WritesTotal);
}

static void
TestFailures (
  unsigned char  *Image,
  unsigned int   ImageSize,
  unsigned char  *Buffer
  )
{
  VTX_ROM_READ_RESULT  Result;

  /* 1. Unknown chipset: an ICH9 LPC and nothing else. */
  ResetMock (MODE_UNKNOWN, Image, ImageSize);
  Check (!VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "unknown chipset: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_NO_CHIPSET, "unknown chipset: named status");
  Check (Result.Rung == VTX_ROM_READ_RUNG_NONE, "unknown chipset: no rung");
  Check (strstr (Result.Detail, "8086:2918") != NULL,
         "unknown chipset: the LPC ID is in the message");
  Check (strstr (Result.Detail, "FFFF:FFFF") != NULL,
         "unknown chipset: the absent AMD slot is in the message");
  Check (gMock.WritesTotal == 0, "unknown chipset: must not write anything");
  printf ("  unknown chipset: %s (%s)\n", Result.Reason, Result.Detail);

  /* 2. ICH7 with no READ slot in OPMENU. */
  ResetMock (MODE_INTEL, Image, ImageSize);
  memset (gMock.OpMenu, 0xAA, sizeof (gMock.OpMenu));
  Check (!VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "no READ slot: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_SPI_DISABLED, "no READ slot: named status");
  Check (strstr (Result.Detail, "no READ") != NULL, "no READ slot: explains why");
  Check (gMock.WritesTotal == 0, "no READ slot: must not write anything");
  printf ("  no READ slot: %s\n", Result.Reason);

  /* 3. ICH7 FCERR. */
  ResetMock (MODE_INTEL, Image, ImageSize);
  gMock.IntelFcerr = 1;
  Check (!VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "FCERR: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_SPI_ERROR, "FCERR: named status");
  Check (Result.Rung == 1, "FCERR: rung 1");
  printf ("  FCERR: %s\n", Result.Reason);

  /* 4. ICH7 SCIP stuck. */
  ResetMock (MODE_INTEL, Image, ImageSize);
  gMock.IntelStuck = 1;
  gMock.Spis      |= 0x0001u;    /* a previous cycle left SCIP set */
  Check (!VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "SCIP stuck: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_SPI_TIMEOUT, "SCIP stuck: named status");
  Check (gMock.WritesTotal == 0, "SCIP stuck: the timeout precedes any write");
  printf ("  SCIP stuck: %s\n", Result.Reason);

  /* 5. AMD access bits cleared. */
  ResetMock (MODE_AMD, Image, ImageSize);
  gMock.AmdCtrl0 = 0;
  Check (!VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "AMD access off: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_SPI_DISABLED, "AMD access off: named status");
  Check (gMock.WritesTotal == 0, "AMD access off: must not write anything");
  printf ("  AMD access off: %s (%s)\n", Result.Reason, Result.Detail);

  /* 6. AMD SMBus companion missing. */
  ResetMock (MODE_AMD, Image, ImageSize);
  gMock.AmdNoSmbus = 1;
  Check (!VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "AMD no SMBus: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_AMD_NO_SMBUS, "AMD no SMBus: named status");
  Check (gMock.WritesTotal == 0, "AMD no SMBus: must not write anything");

  /* 7. AMD pins strapped to GPIO. */
  ResetMock (MODE_AMD, Image, ImageSize);
  gMock.AmdMuxAb = 0x40;
  Check (!VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "AMD mux: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_SPI_DISABLED, "AMD mux: named status");
  Check (gMock.WritesTotal == 0, "AMD mux: must not write anything");

  /* 8. AMD SpiRomEnable clear. */
  ResetMock (MODE_AMD, Image, ImageSize);
  gMock.AmdConfigA0 = AMD_BAR;
  Check (!VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "SpiRomEnable=0: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_SPI_DISABLED, "SpiRomEnable=0: named status");
  Check (gMock.WritesTotal == 0, "SpiRomEnable=0: must not write anything");

  /* 9. AMD BAR invalid. */
  ResetMock (MODE_AMD, Image, ImageSize);
  gMock.AmdConfigA0 = 0xFFFFFFFFu;
  Check (!VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "AMD bad BAR: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_BAR, "AMD bad BAR: named status");
  Check (gMock.WritesTotal == 0, "AMD bad BAR: must not write anything");

  /* 10. AMD execute never clears. */
  ResetMock (MODE_AMD, Image, ImageSize);
  gMock.AmdTimeout = 1;
  Check (!VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "AMD timeout: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_SPI_TIMEOUT, "AMD timeout: named status");
  Check (gMock.WritesOutside == 0, "AMD timeout: every write stayed inside the BAR");

  /* 11. AMD FIFO pointer corruption. */
  ResetMock (MODE_AMD, Image, ImageSize);
  gMock.AmdBadPointer = 1;
  Check (!VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "AMD pointer: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_SPI_ERROR, "AMD pointer: named status");

  /* 12. AMD no marker: all four sizes probed. */
  ResetMock (MODE_AMD, Image, ImageSize);
  memset (gMock.Image + ImageSize - 0x16, 0, 0x16);
  memset (gMock.Image + ImageSize - 16, 0, 16);
  Check (!VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "AMD no image: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_RUNG2, "AMD no image: named status");
  Check (Result.SizesTried == (VTX_ROM_READ_SIZE_512K | VTX_ROM_READ_SIZE_1M |
                               VTX_ROM_READ_SIZE_2M | VTX_ROM_READ_SIZE_4M),
         "AMD no image: 512K/1M/2M/4M were all tried");
  printf ("  AMD no image: %s (%s)\n", Result.Reason, Result.Detail);
  memcpy (gMock.Image + ImageSize - 0x16, "AMIBIOSC", 8);
  memcpy (gMock.Image + ImageSize - 0x0E, "0800", 4);

  /* 13. FCH generation is refused by name. */
  ResetMock (MODE_AMD, Image, ImageSize);
  gMock.AmdDeviceId = 0x790E;
  Check (!VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "FCH: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_UNSUPPORTED, "FCH: named status");
  Check (gMock.WritesTotal == 0, "FCH: must not write anything");
  printf ("  FCH: %s (%s)\n", Result.Reason, Result.Detail);

  /* 14. nVidia strap says LPC. */
  ResetMock (MODE_NV, Image, ImageSize);
  gMock.NvStrap = 0x00;
  Check (!VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "LPC boot: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_NV_LPC_BOOT, "LPC boot: named status");
  Check (gMock.WritesTotal == 0, "LPC boot: must not write anything");
  printf ("  LPC boot: %s (%s)\n", Result.Reason, Result.Detail);

  /* 15. nVidia SMBus device missing. */
  ResetMock (MODE_NV, Image, ImageSize);
  gMock.NvNoSmbus = 1;
  Check (!VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "NV no SMBus: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_NV_NO_SMBUS, "NV no SMBus: named status");
  Check (gMock.WritesTotal == 0, "NV no SMBus: must not write anything");

  /* 16. nVidia SMBus ID outside the supported list. */
  ResetMock (MODE_NV, Image, ImageSize);
  gMock.NvSmbusDeviceId = 0x1234;
  Check (!VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "NV unknown SMBus: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_NO_CHIPSET,
         "NV unknown SMBus: named status");
  Check (strstr (Result.Detail, "10DE:1234") != NULL,
         "NV unknown SMBus: the ID is in the message");
  Check (gMock.WritesTotal == 0, "NV unknown SMBus: must not write anything");
  printf ("  NV unknown SMBus: %s (%s)\n", Result.Reason, Result.Detail);

  /* 17. nVidia bus grant never arrives. */
  ResetMock (MODE_NV, Image, ImageSize);
  gMock.NvNoGrant = 1;
  Check (!VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "NV no grant: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_NV_NO_GRANT, "NV no grant: named status");
  printf ("  NV no grant: %s\n", Result.Reason);

  /* 18. nVidia BAR invalid. */
  ResetMock (MODE_NV, Image, ImageSize);
  gMock.NvBar = 0;
  Check (!VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "NV bad BAR: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_BAR, "NV bad BAR: named status");
  Check (gMock.WritesTotal == 0, "NV bad BAR: must not write anything");

  /* 19. nVidia no marker. */
  ResetMock (MODE_NV, Image, ImageSize);
  memset (gMock.Image + ImageSize - 0x16, 0, 0x16);
  memset (gMock.Image + ImageSize - 16, 0, 16);
  Check (!VtxReadRom (&gIo, Buffer, MAX_BUFFER, &Result), "NV no image: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_RUNG3, "NV no image: named status");
  Check (Result.SizesTried == (VTX_ROM_READ_SIZE_512K | VTX_ROM_READ_SIZE_1M |
                               VTX_ROM_READ_SIZE_2M | VTX_ROM_READ_SIZE_4M),
         "NV no image: 512K/1M/2M/4M were all tried");
  memcpy (gMock.Image + ImageSize - 0x16, "AMIBIOSC", 8);
  memcpy (gMock.Image + ImageSize - 0x0E, "0800", 4);

  /* 20. Small buffer. */
  ResetMock (MODE_INTEL, Image, ImageSize);
  gMock.AliasValid = 1;
  Check (!VtxReadRom (&gIo, Buffer, 0x1000, &Result), "small buffer: must refuse");
  Check (Result.Status == VTX_ROM_READ_REFUSED_BUFFER, "small buffer: named status");
}

int
main (
  void
  )
{
  unsigned char  *Image1M;
  unsigned char  *Image2M;
  unsigned char  *Buffer;

  Buffer  = (unsigned char *)malloc (MAX_BUFFER);
  Image1M = MakeImage (0x100000u);
  Image2M = MakeImage (0x200000u);
  if ((Buffer == NULL) || (Image1M == NULL) || (Image2M == NULL)) {
    printf ("FAIL  out of memory\n");
    return 1;
  }

  printf ("vtx_rom_read mock test (each mock implements the cited register protocol)\n");
  TestRung0 (Image1M, 0x100000u, Buffer);
  TestIntel (Image1M, 0x100000u, Buffer);
  TestIntelOpMenuMoved (Image1M, 0x100000u, Buffer);
  TestAmd (Image1M, 0x100000u, Buffer);
  TestNv (Image2M, 0x200000u, Buffer);
  TestFailures (Image1M, 0x100000u, Buffer);

  free (Image1M);
  free (Image2M);
  free (Buffer);
  printf ("%d checks, %d failure(s)\n", gChecks, gFailures);
  return (gFailures == 0) ? 0 : 1;
}
