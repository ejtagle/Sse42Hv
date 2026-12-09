/** @file
  VtxReadRom(): the runtime flash reader.  See vtx_rom_read.h.

  Compiled only when VTX_ROM_READ_ENABLE is defined: it is not part of any
  default build path until milestone 2 supplies a platform adapter and the first
  on-hardware run has been made.  CI compiles it with the flag and no firmware
  headers so it cannot rot.

  Register facts (all [unverified] in the sense that matters: they come from
  coreboot/u-boot, not from a measurement on this board, which is exactly why
  every failure refuses):

    ICH7/ICH7-M SPI registers live at RCBA + 0x3020 (coreboot
    util/inteltool/spi.c: ICH78_SPIBAR 0x3020; ICH9 moved them to 0x3800).
      +0x00 u16 SPIS   SCIP 0x0001, CDS 0x0004, FCERR 0x0008
      +0x02 u16 SPIC   SCGO 0x0002, DBC 0x3F00, DS 0x4000
      +0x04 u32 SPIA   24-bit flash address
      +0x08 .. 64 bytes of SPID data / pre-op header
    RCBA is 0:1F.0 config dword 0xF0, bits 31:14 (mask 0xFFFFC000).

  There is no flash-size register on ICH7 that this code trusts, so the size is
  tried the way rung 0 tries it: 1/2/4/8 MiB, each validated by the marker that
  must sit at the top of the image.  A wrong guess costs one read cycle.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "vtx_rom_read.h"

#if !defined (VTX_ROM_READ_ENABLE)

//
// Not enabled: this translation unit is deliberately empty.  See the header for
// why (no default build path until milestone 2 and the first hardware run).
//

#else

#define VTX_ROM_BASE_4GIB     0x100000000ull
#define VTX_SPI_OFFSET        0x3020u
#define VTX_SPI_REG_SPIS      0x00u
#define VTX_SPI_REG_SPIC      0x02u
#define VTX_SPI_REG_SPIA      0x04u
#define VTX_SPI_REG_SPID      0x08u

#define VTX_SPIS_SCIP         0x0001u
#define VTX_SPIS_CDS          0x0004u
#define VTX_SPIS_FCERR        0x0008u
#define VTX_SPIC_SCGO         0x0002u
#define VTX_SPIC_OPCODE_READ  2u          /* opcode menu slot for READ (0x03) */
#define VTX_SPID_MAX          64u
#define VTX_SPI_POLL_LIMIT    1000000u

STATIC
VOID
VtxReadZero (
  OUT VOID   *Buffer,
  IN  UINTN  Size
  )
{
  UINT8  *Bytes;
  UINTN  Index;

  Bytes = (UINT8 *)Buffer;
  for (Index = 0; Index < Size; Index++) {
    Bytes[Index] = 0;
  }
}

STATIC
BOOLEAN
VtxReadEqual (
  IN CONST UINT8  *A,
  IN CONST UINT8  *B,
  IN UINT32       Size
  )
{
  UINT32  Index;

  for (Index = 0; Index < Size; Index++) {
    if (A[Index] != B[Index]) {
      return FALSE;
    }
  }
  return TRUE;
}

/**
  Does the top of this candidate image carry a marker we know?

  The AMIBIOSC header sits at Size-0x16 in an AMIBIOS8 image; an Award image
  keeps its reset vector at Size-16 and `*MRB*` at Size-11.  The probe buffer is
  the 32 bytes ending at Size-1, so the AMIBIOSC marker is at probe offset
  0x0A and the reset vector at 0x10.

  This is only the cheap plausibility probe the ladder uses before committing to
  a size.  The full structural gate is VtxRomAnalyse
  (docs/ROM_SELF_ANALYSIS.md section 2.4).
**/
STATIC
BOOLEAN
VtxReadMarkerAt (
  IN CONST UINT8  *Probe
  )
{
  if (VtxReadEqual (Probe + 0x0A, (CONST UINT8 *)"AMIBIOSC", 8)) {
    return TRUE;
  }
  if ((Probe[0x10] == 0xEA) && (Probe[0x11] == 0x5B) && (Probe[0x12] == 0xE0) &&
      (Probe[0x13] == 0x00) && (Probe[0x14] == 0xF0) &&
      VtxReadEqual (Probe + 0x15, (CONST UINT8 *)"*MRB*", 5))
  {
    return TRUE;
  }
  return FALSE;
}

STATIC
VOID
VtxReadDeny (
  OUT VTX_ROM_READ_RESULT  *Result,
  IN VTX_ROM_READ_STATUS   Status,
  IN UINT32                Rung
  )
{
  Result->Status = Status;
  Result->Rung   = Rung;
  Result->Reason = VtxRomReadStatusName (Status);
}

/**
  Rung 0: the flash alias at 4 GiB - Size.

  No register writes at all: a 32-byte probe at one address per candidate size,
  then a dword copy of the one that validated.  The platform hook makes each
  load volatile, so the compiler cannot elide or reorder the copy; the region is
  MTRR-typed write-protected by POST, so caching it is correct.
**/
STATIC
BOOLEAN
VtxReadRung0 (
  IN  CONST VTX_ROM_READ_IO  *Io,
  OUT UINT8                  *Buffer,
  IN  UINT32                 BufferSize,
  OUT VTX_ROM_READ_RESULT    *Result
  )
{
  static CONST UINT32  Sizes[4] = { 0x100000u, 0x200000u, 0x400000u, 0x800000u };
  UINT32               Index;
  UINT32               Size;
  UINT32               Base;
  UINT32               Offset;
  UINT8                Probe[32];

  for (Index = 0; Index < 4; Index++) {
    Size = Sizes[Index];
    if (Size > BufferSize) {
      continue;
    }
    Base = (UINT32)(VTX_ROM_BASE_4GIB - (UINT64)Size);

    //
    // Probe the place the marker must be.  A wrong candidate returns 0xFF or
    // DRAM contents, not the marker, and nothing has been written.
    //
    for (Offset = 0; Offset < sizeof (Probe); Offset += 4) {
      UINT32  Value;

      Value = Io->MemRead32 (Base + Size - 0x20u + Offset);
      Probe[Offset + 0] = (UINT8)(Value & 0xFF);
      Probe[Offset + 1] = (UINT8)((Value >> 8) & 0xFF);
      Probe[Offset + 2] = (UINT8)((Value >> 16) & 0xFF);
      Probe[Offset + 3] = (UINT8)((Value >> 24) & 0xFF);
    }
    if (!VtxReadMarkerAt (Probe)) {
      continue;
    }

    for (Offset = 0; Offset < Size; Offset += 4) {
      UINT32  Value;

      Value = Io->MemRead32 (Base + Offset);
      Buffer[Offset + 0] = (UINT8)(Value & 0xFF);
      Buffer[Offset + 1] = (UINT8)((Value >> 8) & 0xFF);
      Buffer[Offset + 2] = (UINT8)((Value >> 16) & 0xFF);
      Buffer[Offset + 3] = (UINT8)((Value >> 24) & 0xFF);
    }
    for (Offset = 0; Offset < sizeof (Probe); Offset += 4) {
      UINT32  Value;

      Value = Io->MemRead32 (Base + Size - 0x20u + Offset);
      Probe[Offset + 0] = (UINT8)(Value & 0xFF);
      Probe[Offset + 1] = (UINT8)((Value >> 8) & 0xFF);
      Probe[Offset + 2] = (UINT8)((Value >> 16) & 0xFF);
      Probe[Offset + 3] = (UINT8)((Value >> 24) & 0xFF);
    }
    if (!VtxReadMarkerAt (Probe)) {
      continue;
    }

    Result->Status    = VTX_ROM_READ_OK;
    Result->Rung      = 0;
    Result->RomSize   = Size;
    Result->FlashBase = Base;
    Result->ProbeSize = Size;
    Result->Reason    = VtxRomReadStatusName (VTX_ROM_READ_OK);
    return TRUE;
  }
  VtxReadDeny (Result, VTX_ROM_READ_REFUSED_RUNG0, 0);
  return FALSE;
}

//
// The SPI controller accessors.  The only writes in this whole module are here,
// and they are the cycle registers of the controller - never flash contents,
// never a protection setting.
//
STATIC
UINT16
VtxSpiRead16 (
  IN CONST VTX_ROM_READ_IO  *Io,
  IN UINT32                 Address
  )
{
  return Io->MemRead16 (Address);
}

STATIC
VTX_ROM_READ_STATUS
VtxSpiReadBlock (
  IN  CONST VTX_ROM_READ_IO  *Io,
  IN  UINT32                 SpiBar,
  IN  UINT32                 FlashOffset,
  OUT UINT8                  *Data,
  IN  UINT32                 Length,
  OUT UINT32                 *Cycles
  )
{
  UINT32  Spin;
  UINT16  Status;
  UINT32  Index;
  UINT32  Header;

  if ((Length == 0) || (Length > VTX_SPID_MAX)) {
    return VTX_ROM_READ_REFUSED_SPI_ERROR;
  }

  //
  // Wait for any previous cycle, then clear the status bits our own cycles set
  // (write-1-to-clear), so a stale CDS cannot be mistaken for this cycle's.
  //
  for (Spin = 0; Spin < VTX_SPI_POLL_LIMIT; Spin++) {
    Status = VtxSpiRead16 (Io, SpiBar + VTX_SPI_REG_SPIS);
    if ((Status & VTX_SPIS_SCIP) == 0) {
      break;
    }
  }
  if (Spin >= VTX_SPI_POLL_LIMIT) {
    return VTX_ROM_READ_REFUSED_SPI_TIMEOUT;
  }
  Io->MemWrite16 (SpiBar + VTX_SPI_REG_SPIS, (UINT16)(VTX_SPIS_CDS | VTX_SPIS_FCERR));

  //
  // Address register, then the pre-op header: opcode 0x03 and the three
  // address bytes in the first dword of SPID.  Opcode 0x03 is READ; the write
  // and erase opcodes (0x02, 0x06, 0xD8) are never emitted anywhere in this
  // module.
  //
  Io->MemWrite32 (SpiBar + VTX_SPI_REG_SPIA, FlashOffset & 0x00FFFFFFu);
  Header = 0x03u |
           (((FlashOffset >> 16) & 0xFFu) << 8) |
           (((FlashOffset >> 8) & 0xFFu) << 16) |
           ((FlashOffset & 0xFFu) << 24);
  Io->MemWrite32 (SpiBar + VTX_SPI_REG_SPID, Header);

  //
  // Start: SCGO | opcode slot 2 | (Length - 1) in DBC.  DS stays clear: this is
  // a read into SPID, not a direct write to the flash array.
  //
  Io->MemWrite16 (SpiBar + VTX_SPI_REG_SPIC,
                  (UINT16)(VTX_SPIC_SCGO |
                           (VTX_SPIC_OPCODE_READ << 4) |
                           ((Length - 1) << 8)));

  for (Spin = 0; Spin < VTX_SPI_POLL_LIMIT; Spin++) {
    Status = VtxSpiRead16 (Io, SpiBar + VTX_SPI_REG_SPIS);
    if ((Status & (VTX_SPIS_CDS | VTX_SPIS_FCERR)) != 0) {
      break;
    }
  }
  if (Spin >= VTX_SPI_POLL_LIMIT) {
    return VTX_ROM_READ_REFUSED_SPI_TIMEOUT;
  }
  if ((Status & VTX_SPIS_FCERR) != 0) {
    return VTX_ROM_READ_REFUSED_SPI_ERROR;
  }

  for (Index = 0; Index < Length; Index += 4) {
    UINT32  Word;
    UINT32  Chunk;

    Word = Io->MemRead32 (SpiBar + VTX_SPI_REG_SPID + Index);
    for (Chunk = 0; (Chunk < 4) && ((Index + Chunk) < Length); Chunk++) {
      Data[Index + Chunk] = (UINT8)((Word >> (8 * Chunk)) & 0xFF);
    }
  }
  (*Cycles)++;
  return VTX_ROM_READ_OK;
}

/**
  Read the 32 bytes that must carry the marker for this candidate size.

  The probe window ends at Size-1, so one cycle reads it: the marker's position
  is fixed relative to the top of the image.
**/
STATIC
VTX_ROM_READ_STATUS
VtxReadProbeTop (
  IN  CONST VTX_ROM_READ_IO  *Io,
  IN  UINT32                 SpiBar,
  IN  UINT32                 Size,
  OUT UINT8                  *Probe,
  OUT UINT32                 *Cycles
  )
{
  return VtxSpiReadBlock (Io, SpiBar, Size - 0x20u, Probe, 32, Cycles);
}

/**
  Rung 1: read the flash through the ICH7 legacy SPI port.

  The size is not discoverable from a register this code trusts, so each
  candidate is probed at its top first (one 32-byte cycle); only a candidate
  whose marker validates is read in full.
**/
STATIC
BOOLEAN
VtxReadRung1 (
  IN  CONST VTX_ROM_READ_IO  *Io,
  OUT UINT8                  *Buffer,
  IN  UINT32                 BufferSize,
  OUT VTX_ROM_READ_RESULT    *Result
  )
{
  static CONST UINT32  Sizes[4] = { 0x100000u, 0x200000u, 0x400000u, 0x800000u };
  UINT32               Rcba;
  UINT32               SpiBar;
  UINT32               Index;
  UINT32               Size;
  UINT32               Offset;
  UINT32               Cycles;
  UINT8                Probe[32];
  VTX_ROM_READ_STATUS  Status;

  Rcba                = Io->PciRead32 (0, 0x1F, 0, 0xF0) & 0xFFFFC000u;
  SpiBar              = Rcba + VTX_SPI_OFFSET;
  Result->Rcba        = Rcba;
  Result->SpiBar      = SpiBar;
  Result->PciVendorId = (UINT16)(Io->PciRead32 (0, 0x1F, 0, 0x00) & 0xFFFFu);
  Result->PciDeviceId = (UINT16)((Io->PciRead32 (0, 0x1F, 0, 0x00) >> 16) & 0xFFFFu);

  //
  // A plausible RCBA is 16 KiB aligned and inside MMIO space.  A zero or
  // misaligned value means there is no ICH7 here (or firmware cleared it), and
  // writing there would land in DRAM: refuse before the first register write.
  //
  if ((Rcba == 0) || ((Rcba & 0x3FFFu) != 0) || (SpiBar < 0x80000000u)) {
    VtxReadDeny (Result, VTX_ROM_READ_REFUSED_NO_CHIPSET, 1);
    return FALSE;
  }

  for (Index = 0; Index < 4; Index++) {
    Size = Sizes[Index];
    if (Size > BufferSize) {
      continue;
    }
    Cycles = 0;

    Status = VtxReadProbeTop (Io, SpiBar, Size, Probe, &Cycles);
    if (Status != VTX_ROM_READ_OK) {
      VtxReadDeny (Result, Status, 1);
      Result->SpiCycles = Cycles;
      return FALSE;
    }
    if (!VtxReadMarkerAt (Probe)) {
      continue;
    }

    for (Offset = 0; Offset < Size; Offset += VTX_SPID_MAX) {
      UINT32  Chunk;

      Chunk = Size - Offset;
      if (Chunk > VTX_SPID_MAX) {
        Chunk = VTX_SPID_MAX;
      }
      Status = VtxSpiReadBlock (Io, SpiBar, Offset, Buffer + Offset, Chunk, &Cycles);
      if (Status != VTX_ROM_READ_OK) {
        VtxReadDeny (Result, Status, 1);
        Result->SpiCycles = Cycles;
        return FALSE;
      }
    }
    if (!VtxReadMarkerAt (Buffer + Size - 0x20u)) {
      continue;
    }

    Result->Status    = VTX_ROM_READ_OK;
    Result->Rung      = 1;
    Result->RomSize   = Size;
    Result->FlashBase = 0;
    Result->ProbeSize = Size;
    Result->SpiCycles = Cycles;
    Result->Reason    = VtxRomReadStatusName (VTX_ROM_READ_OK);
    return TRUE;
  }

  VtxReadDeny (Result, VTX_ROM_READ_REFUSED_RUNG1, 1);
  return FALSE;
}

CONST CHAR8 *
VtxRomReadStatusName (
  IN VTX_ROM_READ_STATUS Status
  )
{
  switch (Status) {
    case VTX_ROM_READ_OK:
      return "OK";
    case VTX_ROM_READ_REFUSED_BUFFER:
      return "REFUSED_BUFFER";
    case VTX_ROM_READ_REFUSED_RUNG0:
      return "REFUSED_RUNG0_NO_ALIAS";
    case VTX_ROM_READ_REFUSED_NO_CHIPSET:
      return "REFUSED_RUNG1_NO_ICH7_SPI";
    case VTX_ROM_READ_REFUSED_SPI_TIMEOUT:
      return "REFUSED_RUNG1_SPI_TIMEOUT";
    case VTX_ROM_READ_REFUSED_SPI_ERROR:
      return "REFUSED_RUNG1_SPI_FCERR";
    case VTX_ROM_READ_REFUSED_RUNG1:
      return "REFUSED_RUNG1_NO_IMAGE";
    default:
      return "REFUSED_UNKNOWN";
  }
}

BOOLEAN
VtxReadRom (
  IN  CONST VTX_ROM_READ_IO  *Io,
  OUT UINT8                  *Buffer,
  IN  UINT32                 BufferSize,
  OUT VTX_ROM_READ_RESULT    *Result
  )
{
  if (Result == NULL) {
    return FALSE;
  }
  VtxReadZero (Result, sizeof (*Result));
  Result->Rung   = VTX_ROM_READ_RUNG_NONE;
  Result->Reason = VtxRomReadStatusName (VTX_ROM_READ_REFUSED_RUNG0);

  if ((Io == NULL) || (Io->PciRead32 == NULL) || (Io->MemRead32 == NULL) ||
      (Io->MemRead16 == NULL) || (Io->MemWrite16 == NULL) ||
      (Io->MemWrite32 == NULL) || (Buffer == NULL) || (BufferSize < 0x10000u))
  {
    VtxReadDeny (Result, VTX_ROM_READ_REFUSED_BUFFER, VTX_ROM_READ_RUNG_NONE);
    return FALSE;
  }

  //
  // Rung 0 first: it writes nothing at all.  Only if it cannot produce a
  // plausible image does the ladder touch a register.
  //
  if (VtxReadRung0 (Io, Buffer, BufferSize, Result)) {
    return TRUE;
  }
  return VtxReadRung1 (Io, Buffer, BufferSize, Result);
}

#endif // VTX_ROM_READ_ENABLE
