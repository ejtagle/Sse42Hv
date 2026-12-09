/** @file
  VtxReadRom(): the runtime flash reader.  See vtx_rom_read.h and
  docs/SPI_ROM_BACKENDS.md for the register facts and their citations.

  Compiled only when VTX_ROM_READ_ENABLE is defined: it is not part of any
  default build path until a platform adapter is wired and the first
  on-hardware run has been made.  CI compiles it with the flag and no firmware
  headers so it cannot rot.

  The three SPI backends are deliberately narrow.  Each one was written from a
  specific open-source implementation, not from a datasheet guess:

    rung 1  Intel ICH7   flashrom/ichspi.c:ich7_run_opcode() and
                         flashrom/chipset_enable.c:enable_flash_ich_spi()
    rung 2  AMD SB       flashrom/sb600spi.c:sb600_spi_send_command() and
                         sb600_probe_spi(), with coreboot
                         src/southbridge/amd/sb700/spi.c:spi_ctrlr_xfer()
                         as the second source
    rung 3  nVidia MCP    flashrom/mcp6x_spi.c:mcp6x_spi_init(),
                         mcp6x_request_spibus() and the bit-bang callbacks

  Every constant below carries the file and function it came from.  Where the
  open-source implementation and the old rung-1 code disagreed, the
  open-source implementation wins and the difference is called out in the
  comment: see VTX_ICH7_OPCODE_* and VtxReadRung1().

  There is no flash-size register on any of the three controllers that this
  code trusts, so each rung probes candidate sizes by the marker that must sit
  at the top of the image.  A wrong BAR, a wrong register offset or a wrong
  opcode therefore produces a refusal, not a plausible-looking ROM.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "vtx_rom_read.h"

#if !defined (VTX_ROM_READ_ENABLE)

//
// Not enabled: this translation unit is deliberately empty.  See the header for
// why (no default build path until a platform adapter and the first hardware
// run).
//

#else

/* ------------------------------------------------------------------------- */
/* Rung 0: the 4 GiB alias                                                    */
/* ------------------------------------------------------------------------- */
#define VTX_ROM_BASE_4GIB     0x100000000ull

/* ------------------------------------------------------------------------- */
/* Rung 1: Intel ICH7 legacy SPI                                              */
/*                                                                            */
/* flashrom/ichspi.c:                                                         */
/*   ICH7_REG_SPIS  0x00 (u16)  SPIS_SCIP 0x0001, SPIS_CDS 0x0004,            */
/*                              SPIS_FCERR 0x0008, reserved mask 0x7FF0       */
/*   ICH7_REG_SPIC  0x02 (u16)  SPIC_SCGO 0x0002, SPIC_DS 0x4000,             */
/*                              DBC in bits 13:8 (count-1)                    */
/*   ICH7_REG_SPIA  0x04 (u32)  24-bit flash address                          */
/*   ICH7_REG_SPID0 0x08        64 data bytes                                 */
/*   ICH7_REG_OPMENU 0x58 (u64) eight opcode bytes                            */
/* flashrom/chipset_enable.c:enable_flash_ich_spi():                         */
/*   RCBA = pci_read_long(0:1F.0, 0xf0) & 0xffffc000, SPIBAR = RCBA+0x3020.   */
/*                                                                            */
/* The opcode index is NOT hard-coded.  ich7_run_opcode() locates the         */
/* requested opcode in the controller's OPMENU and passes that index in       */
/* SPIC bits 6:4.  The slot differs by controller state: the ICH7 reset menu  */
/* (modelled by hw/bochs/patches/0009) has 0x03 at slot 2, while flashrom's   */
/* O_ST_M25P, which it programs when the controller is unlocked, has 0x03 at  */
/* slot 1.  We read OPMENU itself and refuse if 0x03 is absent, rather than   */
/* reprogramming it (a protected configuration write this reader never        */
/* performs) or assuming either slot.                                         */
/* ------------------------------------------------------------------------- */
#define VTX_SPI_OFFSET          0x3020u
#define VTX_SPI_REG_SPIS        0x00u
#define VTX_SPI_REG_SPIC        0x02u
#define VTX_SPI_REG_SPIA        0x04u
#define VTX_SPI_REG_SPID        0x08u
#define VTX_SPI_REG_OPMENU      0x58u

#define VTX_SPIS_SCIP           0x0001u
#define VTX_SPIS_CDS            0x0004u
#define VTX_SPIS_FCERR          0x0008u
#define VTX_SPIS_RESERVED       0x7FF0u
#define VTX_SPIC_SCGO           0x0002u
#define VTX_SPIC_DS             0x4000u
#define VTX_SPID_MAX            64u
#define VTX_SPI_POLL_LIMIT      1000000u

/* ------------------------------------------------------------------------- */
/* Rung 2: AMD SB600/SB700/710/750/SB800/810/850 SPI ROM controller           */
/*                                                                            */
/* flashrom/sb600spi.c:                                                       */
/*   sb600_probe_spi(): SPI Base_Addr = pci_read_long(0:14.3, 0xa0) &          */
/*                      0xffffffe0.  The low five bits are flags              */
/*                      (AltSpiCSEnable bit0, SpiRomEnable bit1,              */
/*                      AbortEnable bit2).                                    */
/*   determine_generation(): device 0x438d = SB6xx; 0x439d = SB7xx/SP5100 or  */
/*                      SB8xx/SB9xx, distinguished by the 1002:4385 SMBus     */
/*                      revision (config 0x08): 0x39..0x3d vs 0x40..0x42.     */
/*   sb600_spi_send_command():                                                */
/*     BAR+0x00  opcode byte (SPI_Cntrl0 bits 7:0, "SPI_OpCode")              */
/*     BAR+0x01  (RxByteCount << 4) | TxByteCount                             */
/*               (SPI_Cntrl0 bits 11:8 / 15:12)                               */
/*     BAR+0x02  bit0 ExecuteOpCode, bit4 FifoPtrClr, bit5 FifoPtrInc         */
/*     BAR+0x0C  SPI_Cntrl1 bits 7:0, the 8-byte TX/RX FIFO port              */
/*     BAR+0x0D  bits 2:0 FifoPtr, bits 5:4 NormSpeed                         */
/*   The controller takes the command opcode, not a command index, and the    */
/*   first TxByteCount bytes are the three address bytes.  Read data is       */
/*   capped at FIFO_SIZE_OLD = 8 bytes per cycle.                             */
/*                                                                            */
/* coreboot src/southbridge/amd/sb700/spi.c:spi_ctrlr_xfer() independently    */
/*   confirms: BAR = pci_read_config32(dev 0:0x14.3, 0xa0) & ~0x1f; opcode at */
/*   +0x00; count at +0x01; execute/FIFO-reset at +0x02; FIFO at +0x0C;       */
/*   pointer at +0x0D; max transfer 8 bytes.                                  */
/*                                                                            */
/* AMD SB700/710/750 Register Reference Guide 3.1.3 (the register names used  */
/* in the comments above) also gives the protection semantics quoted in       */
/* VtxReadRung2().  Nothing in this file writes SPI_Cntrl0 as a 32-bit value, */
/* because bits 22 and 23 (SpiAccessMacRomEn / SpiHostAccessRomEn) are         */
/* clear-once.                                                                */
/* ------------------------------------------------------------------------- */
#define VTX_AMD_PCI_DEV         0x14u
#define VTX_AMD_PCI_FN          0x03u
#define VTX_AMD_REG_BAR         0xA0u
#define VTX_AMD_BAR_MASK        0xFFFFFFE0u

#define VTX_AMD_REG_CNTRL0      0x00u
#define VTX_AMD_REG_RWCOUNT     0x01u
#define VTX_AMD_REG_CONTROL     0x02u
#define VTX_AMD_REG_FIFO        0x0Cu
#define VTX_AMD_REG_FIFOPTR     0x0Du

#define VTX_AMD_CNTRL_EXECUTE   0x01u
#define VTX_AMD_CNTRL_FIFO_CLR  0x10u

#define VTX_AMD_CNTRL0_ACCESS_MAC   (1u << 22)
#define VTX_AMD_CNTRL0_ACCESS_HOST  (1u << 23)
#define VTX_AMD_CNTRL0_ACCESS_BOTH  (VTX_AMD_CNTRL0_ACCESS_MAC | VTX_AMD_CNTRL0_ACCESS_HOST)

#define VTX_AMD_FIFO_SIZE       8u
#define VTX_AMD_OPCODE_READ     0x03u

/* ------------------------------------------------------------------------- */
/* Rung 3: nVidia MCP55/61/65/67/68/MCP78/MCP79/MCP89                         */
/*                                                                            */
/* There is no register FIFO on these parts.  flashrom/mcp6x_spi.c drives the */
/* SPI bus as five GPIO bits in the SMBus device's 64 KiB MMIO BAR:           */
/*   mcp6x_spi_init(): find the 0x10de SMBus device by PCI class 0x0c05,      */
/*     read its config dword 0x74, mask with ~0xffff, map 0x544 bytes.        */
/*   mcp6x_request_spibus(): read BAR+0x530, set bit 0 (REQUEST), wait for    */
/*     bit 8 (GRANT) in the 16-bit value.                                     */
/*   mcp6x_bitbang_set_cs():   bit 1 (CS#, active low)                        */
/*   mcp6x_bitbang_set_sck():  bit 2 (SCK)                                    */
/*   mcp6x_bitbang_set_mosi(): bit 3 (MOSI)                                   */
/*   mcp6x_bitbang_get_miso(): bit 4 (MISO)                                   */
/*   mcp6x_release_spibus():  clear bit 0.                                    */
/*   bitbang_spi.c:bitbang_spi_write_byte()/read_byte(): mode 0, MSB first,   */
/*     sample MISO after the rising SCK edge.                                 */
/*                                                                            */
/* The ISA/LPC bridge is not at 0:0x0A.0: flashrom's chipset table matches     */
/* the MCP55 (0x0360..0x0367), MCP61 (0x03e0/1/3), MCP65 (0x0440..0x0443),    */
/* MCP67 (0x0548), MCP78S (0x075c/d), MCP73 (0x07d7), MCP79 (0x0aac..af) and  */
/* MCP89 (0x0d80) ISA bridges anywhere on bus 0, and                         */
/* enable_flash_mcp6x_7x() reads ISA config 0x8a bits 6:5: 0b10 means the     */
/* flash is on SPI.  We therefore scan bus 0 for the ISA bridge instead of    */
/* trusting a hard-coded device number.                                       */
/* ------------------------------------------------------------------------- */
#define VTX_NV_GPIO             0x530u
#define VTX_NV_GPIO_REQUEST     0x01u
#define VTX_NV_GPIO_CS          0x02u
#define VTX_NV_GPIO_SCK         0x04u
#define VTX_NV_GPIO_MOSI        0x08u
#define VTX_NV_GPIO_MISO        0x10u
#define VTX_NV_GPIO_GRANT       0x0100u

#define VTX_NV_REG_BAR          0x74u
#define VTX_NV_BAR_MASK         0xFFFF0000u
#define VTX_NV_ISA_STRAP        0x8Au
#define VTX_NV_STRAP_SPI        0x02u
#define VTX_NV_OPCODE_READ      0x03u
#define VTX_NV_BLOCK            4096u
#define VTX_NV_POLL_LIMIT       1000000u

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
UINTN
VtxReadStrLen (
  IN CONST CHAR8  *Text
  )
{
  UINTN  Len;

  Len = 0;
  while (Text[Len] != 0) {
    Len++;
  }
  return Len;
}

STATIC
VOID
VtxReadDetailAppend (
  IN OUT VTX_ROM_READ_RESULT  *Result,
  IN CONST CHAR8              *Text
  )
{
  UINTN  Len;

  Len = VtxReadStrLen (Result->Detail);
  while ((*Text != 0) && ((Len + 1) < VTX_ROM_READ_DETAIL_MAX)) {
    Result->Detail[Len++] = *Text++;
  }
  Result->Detail[Len] = 0;
}

STATIC
VOID
VtxReadDetailHex (
  IN OUT VTX_ROM_READ_RESULT  *Result,
  IN UINT32                   Value,
  IN UINT32                   Digits
  )
{
  CHAR8   Text[9];
  UINT32  Index;
  UINT32  Nibble;

  if (Digits > 8) {
    Digits = 8;
  }
  for (Index = 0; Index < Digits; Index++) {
    Nibble = (Value >> (4 * (Digits - 1 - Index))) & 0xFu;
    Text[Index] = (CHAR8)((Nibble < 10) ? ('0' + Nibble) : ('A' + Nibble - 10));
  }
  Text[Digits] = 0;
  VtxReadDetailAppend (Result, Text);
}

STATIC
VOID
VtxReadDetailId (
  IN OUT VTX_ROM_READ_RESULT  *Result,
  IN CONST CHAR8              *Label,
  IN UINT16                   VendorId,
  IN UINT16                   DeviceId
  )
{
  VtxReadDetailAppend (Result, Label);
  VtxReadDetailAppend (Result, "=");
  VtxReadDetailHex (Result, VendorId, 4);
  VtxReadDetailAppend (Result, ":");
  VtxReadDetailHex (Result, DeviceId, 4);
}

STATIC
VOID
VtxReadDetailSizes (
  IN OUT VTX_ROM_READ_RESULT  *Result,
  IN UINT32                   SizesTried
  )
{
  static CONST UINT32  Bits[5]  = {
    VTX_ROM_READ_SIZE_512K, VTX_ROM_READ_SIZE_1M, VTX_ROM_READ_SIZE_2M,
    VTX_ROM_READ_SIZE_4M,   VTX_ROM_READ_SIZE_8M
  };
  static CONST CHAR8   *Names[5] = { "512K", "1M", "2M", "4M", "8M" };
  UINT32               Index;
  BOOLEAN              First;

  VtxReadDetailAppend (Result, "tried=");
  First = TRUE;
  for (Index = 0; Index < 5; Index++) {
    if ((SizesTried & Bits[Index]) == 0) {
      continue;
    }
    if (!First) {
      VtxReadDetailAppend (Result, ",");
    }
    VtxReadDetailAppend (Result, Names[Index]);
    First = FALSE;
  }
  if (First) {
    VtxReadDetailAppend (Result, "none");
  }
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

/* ------------------------------------------------------------------------- */
/* Chipset detection: pick exactly one backend from the PCI IDs               */
/* ------------------------------------------------------------------------- */
typedef enum {
  VtxBackendNone = 0,
  VtxBackendIch7,
  VtxBackendAmdSb,
  VtxBackendNvMcp
} VTX_READ_BACKEND;

/**
  The ICH7 LPC bridge IDs flashrom/chipset_enable.c's table pairs with
  enable_flash_ich7(): ICH7DH 0x27b0, ICH7/ICH7R 0x27b8, ICH7M 0x27b9,
  NM10 0x27bc, ICH7MDH 0x27bd, EP80579 0x5031.
**/
STATIC
BOOLEAN
VtxReadIsIch7 (
  IN UINT16  DeviceId
  )
{
  switch (DeviceId) {
    case 0x27B0:
    case 0x27B8:
    case 0x27B9:
    case 0x27BC:
    case 0x27BD:
    case 0x5031:
      return TRUE;
    default:
      return FALSE;
  }
}

/**
  The AMD LPC bridge IDs flashrom/sb600spi.c:determine_generation() accepts:
  SB600 0x438d and SB7xx/SB8xx/SB9xx 0x439d.  The later FCH parts 0x780e and
  0x790e are recognised only so rung 2 can refuse them by name: they are
  outside the K8/K10 target and their SPI100 interface is a different
  register set (flashrom selects spi100_spi_send_command() for Yangtze and
  Promontory).
**/
STATIC
BOOLEAN
VtxReadIsAmdSb (
  IN UINT16  DeviceId
  )
{
  return (BOOLEAN)((DeviceId == 0x438D) || (DeviceId == 0x439D));
}

STATIC
BOOLEAN
VtxReadIsAmdFch (
  IN UINT16  DeviceId
  )
{
  return (BOOLEAN)((DeviceId == 0x780E) || (DeviceId == 0x790E));
}

/**
  The nVidia ISA/LPC bridge IDs flashrom/chipset_enable.c pairs with
  enable_flash_mcp6x_7x().  Matched by ID during a bus-0 scan, not by a
  hard-coded device number.
**/
STATIC
BOOLEAN
VtxReadIsNvIsa (
  IN UINT16  DeviceId
  )
{
  if ((DeviceId >= 0x0360) && (DeviceId <= 0x0367)) {
    return TRUE;
  }
  switch (DeviceId) {
    case 0x03E0:
    case 0x03E1:
    case 0x03E3:
    case 0x0440:
    case 0x0441:
    case 0x0442:
    case 0x0443:
    case 0x0548:
    case 0x075C:
    case 0x075D:
    case 0x07D7:
    case 0x0AAC:
    case 0x0AAD:
    case 0x0AAE:
    case 0x0AAF:
    case 0x0D80:
      return TRUE;
    default:
      return FALSE;
  }
}

/**
  The MCP SMBus device IDs this reader accepts, from pci.ids and the MCP6x
  family flashrom's driver was written for: MCP55 0x0368, MCP61 0x03eb,
  MCP65 0x0446, MCP67/MCP68 0x0542, MCP78S 0x0752, MCP73 0x07d8, MCP79
  0x0aa2, MCP89 0x0d79.  An ID outside this list is refused with the ID in
  Detail rather than driven.
**/
STATIC
BOOLEAN
VtxReadIsNvSmbus (
  IN UINT16  DeviceId
  )
{
  switch (DeviceId) {
    case 0x0368:
    case 0x03EB:
    case 0x0446:
    case 0x0542:
    case 0x0752:
    case 0x07D8:
    case 0x0AA2:
    case 0x0D79:
      return TRUE;
    default:
      return FALSE;
  }
}

/**
  Find the nVidia ISA bridge on bus 0.  Reading PCI config is side-effect free;
  no SPI register is touched until a backend has been selected.
**/
STATIC
BOOLEAN
VtxReadFindNvIsa (
  IN  CONST VTX_ROM_READ_IO  *Io,
  OUT UINT8                  *Bus,
  OUT UINT8                  *Device,
  OUT UINT8                  *Function,
  OUT UINT16                 *VendorId,
  OUT UINT16                 *DeviceId
  )
{
  UINT8   Dev;
  UINT8   Fn;
  UINT32  Id;

  for (Dev = 0; Dev < 32; Dev++) {
    for (Fn = 0; Fn < 8; Fn++) {
      Id = Io->PciRead32 (0, Dev, Fn, 0x00);
      if (Id == 0xFFFFFFFFu) {
        continue;
      }
      if (((UINT16)(Id & 0xFFFFu) == 0x10DEu) &&
          VtxReadIsNvIsa ((UINT16)((Id >> 16) & 0xFFFFu)))
      {
        *Bus      = 0;
        *Device   = Dev;
        *Function = Fn;
        *VendorId = (UINT16)(Id & 0xFFFFu);
        *DeviceId = (UINT16)((Id >> 16) & 0xFFFFu);
        return TRUE;
      }
    }
  }
  return FALSE;
}

/**
  Choose one backend, and record why.  This never writes anything, and it
  never falls through to "try the next controller anyway": an unrecognised
  platform returns VtxBackendNone with both candidate IDs in Result->Detail.
**/
STATIC
VTX_READ_BACKEND
VtxReadSelect (
  IN  CONST VTX_ROM_READ_IO  *Io,
  OUT VTX_ROM_READ_RESULT    *Result
  )
{
  UINT32         Id;
  UINT32         AmdId;
  UINT16         VendorId;
  UINT16         DeviceId;
  UINT8          Bus;
  UINT8          Device;
  UINT8          Function;

  Result->PciVendorId = 0xFFFFu;
  Result->PciDeviceId = 0xFFFFu;
  Result->Detail[0]   = 0;

  Id = Io->PciRead32 (0, 0x1F, 0, 0x00);
  if (Id == 0xFFFFFFFFu) {
    VendorId = 0xFFFFu;
    DeviceId = 0xFFFFu;
  } else {
    VendorId = (UINT16)(Id & 0xFFFFu);
    DeviceId = (UINT16)((Id >> 16) & 0xFFFFu);
  }
  VtxReadDetailId (Result, "1F.0", VendorId, DeviceId);

  if ((VendorId == 0x8086u) && VtxReadIsIch7 (DeviceId)) {
    Result->PciVendorId     = VendorId;
    Result->PciDeviceId     = DeviceId;
    Result->ChipsetBus      = 0;
    Result->ChipsetDevice   = 0x1F;
    Result->ChipsetFunction = 0;
    Result->BarVendorId     = VendorId;
    Result->BarDeviceId     = DeviceId;
    Result->BarBus          = 0;
    Result->BarDevice       = 0x1F;
    Result->BarFunction     = 0;
    return VtxBackendIch7;
  }

  AmdId = Io->PciRead32 (0, VTX_AMD_PCI_DEV, VTX_AMD_PCI_FN, 0x00);
  if (AmdId == 0xFFFFFFFFu) {
    VendorId = 0xFFFFu;
    DeviceId = 0xFFFFu;
  } else {
    VendorId = (UINT16)(AmdId & 0xFFFFu);
    DeviceId = (UINT16)((AmdId >> 16) & 0xFFFFu);
  }
  VtxReadDetailId (Result, " 14.3", VendorId, DeviceId);

  if ((VendorId == 0x1002u) &&
      (VtxReadIsAmdSb (DeviceId) || VtxReadIsAmdFch (DeviceId)))
  {
    Result->PciVendorId     = VendorId;
    Result->PciDeviceId     = DeviceId;
    Result->ChipsetBus      = 0;
    Result->ChipsetDevice   = VTX_AMD_PCI_DEV;
    Result->ChipsetFunction = VTX_AMD_PCI_FN;
    Result->BarVendorId     = VendorId;
    Result->BarDeviceId     = DeviceId;
    Result->BarBus          = 0;
    Result->BarDevice       = VTX_AMD_PCI_DEV;
    Result->BarFunction     = VTX_AMD_PCI_FN;
    return VtxBackendAmdSb;
  }

  if (VtxReadFindNvIsa (Io, &Bus, &Device, &Function, &VendorId, &DeviceId)) {
    Result->PciVendorId     = VendorId;
    Result->PciDeviceId     = DeviceId;
    Result->ChipsetBus      = Bus;
    Result->ChipsetDevice   = Device;
    Result->ChipsetFunction = Function;
    return VtxBackendNvMcp;
  }

  return VtxBackendNone;
}

/* ------------------------------------------------------------------------- */
/* Rung 0: the flash alias at 4 GiB - Size                                    */
/* ------------------------------------------------------------------------- */
/**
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
  static CONST UINT32  Masks[4] = {
    VTX_ROM_READ_SIZE_1M, VTX_ROM_READ_SIZE_2M,
    VTX_ROM_READ_SIZE_4M, VTX_ROM_READ_SIZE_8M
  };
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
    Result->SizesTried |= Masks[Index];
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
    Result->Rung      = VTX_ROM_READ_RUNG_ALIAS;
    Result->RomSize   = Size;
    Result->FlashBase = Base;
    Result->ProbeSize = Size;
    Result->Reason    = VtxRomReadStatusName (VTX_ROM_READ_OK);
    Result->Detail[0] = 0;
    VtxReadDetailAppend (Result, "alias base=0x");
    VtxReadDetailHex (Result, Base, 8);
    VtxReadDetailAppend (Result, " size=0x");
    VtxReadDetailHex (Result, Size, 8);
    return TRUE;
  }
  VtxReadDeny (Result, VTX_ROM_READ_REFUSED_RUNG0, VTX_ROM_READ_RUNG_ALIAS);
  Result->Detail[0] = 0;
  VtxReadDetailSizes (Result, Result->SizesTried);
  VtxReadDetailAppend (Result, " no alias marker");
  return FALSE;
}

/* ------------------------------------------------------------------------- */
/* Rung 1: Intel ICH7                                                        */
/* ------------------------------------------------------------------------- */
/**
  Read one 64-byte-max ICH7 cycle.  This is the sequence in
  flashrom/ichspi.c:ich7_run_opcode(), in the same order:

    1. wait SPIS.SCIP clear
    2. SPIA = offset (preserve SPIA's reserved upper bits)
    3. SPIS = reserved | CDS | FCERR   (write-1-to-clear our own status)
    4. SPIC = DS | (count-1)<<8 | opcode_index<<4 | SCGO
    5. wait SPIS.CDS or SPIS.FCERR
    6. FCERR -> error; else read SPID0..N

  The opcode itself is the OPMENU entry at opcode_index, so the caller has
  already located 0x03 there.  No SPID pre-op header is written: SPID is the
  data buffer on ICH7, and mixing the two is what the old code did.
**/
STATIC
VTX_ROM_READ_STATUS
VtxSpiReadBlock (
  IN  CONST VTX_ROM_READ_IO  *Io,
  IN  UINT32                 SpiBar,
  IN  UINT32                 OpcodeIndex,
  IN  UINT32                 FlashOffset,
  OUT UINT8                  *Data,
  IN  UINT32                 Length,
  OUT UINT32                 *Cycles
  )
{
  UINT32  Spin;
  UINT16  Status;
  UINT32  Index;
  UINT32  Value;
  UINT16  Command;

  if ((Length == 0) || (Length > VTX_SPID_MAX)) {
    return VTX_ROM_READ_REFUSED_SPI_ERROR;
  }

  //
  // 1. A previous cycle must be finished before SPIA/SPIC are rewritten.
  //
  for (Spin = 0; Spin < VTX_SPI_POLL_LIMIT; Spin++) {
    Status = Io->MemRead16 (SpiBar + VTX_SPI_REG_SPIS);
    if ((Status & VTX_SPIS_SCIP) == 0) {
      break;
    }
  }
  if (Spin >= VTX_SPI_POLL_LIMIT) {
    return VTX_ROM_READ_REFUSED_SPI_TIMEOUT;
  }

  //
  // 2. Address.  Keep the reserved upper bits, as ich7_run_opcode() does.
  //
  Value = Io->MemRead32 (SpiBar + VTX_SPI_REG_SPIA) & 0xFF000000u;
  Io->MemWrite32 (SpiBar + VTX_SPI_REG_SPIA, Value | (FlashOffset & 0x00FFFFFFu));

  //
  // 3. Clear the status bits our own cycle will set.  Write-1-to-clear: this
  // writes only CDS/FCERR, never a flash byte.
  //
  Status = Io->MemRead16 (SpiBar + VTX_SPI_REG_SPIS);
  Io->MemWrite16 (
    SpiBar + VTX_SPI_REG_SPIS,
    (UINT16)((Status & VTX_SPIS_RESERVED) | VTX_SPIS_CDS | VTX_SPIS_FCERR)
    );

  //
  // 4. Start.  DS is set for a data cycle; DBC is count-1; the opcode index
  // selects the OPMENU entry the caller found 0x03 in.  ACS/SPOP stay clear:
  // this is a single read, not an atomic pre-op sequence.
  //
  Command = (UINT16)(VTX_SPIC_DS |
                     (((Length - 1) & 0x3Fu) << 8) |
                     ((OpcodeIndex & 0x07u) << 4) |
                     VTX_SPIC_SCGO);
  Io->MemWrite16 (SpiBar + VTX_SPI_REG_SPIC, Command);

  //
  // 5. Wait for cycle done or flash cycle error.
  //
  for (Spin = 0; Spin < VTX_SPI_POLL_LIMIT; Spin++) {
    Status = Io->MemRead16 (SpiBar + VTX_SPI_REG_SPIS);
    if ((Status & (VTX_SPIS_CDS | VTX_SPIS_FCERR)) != 0) {
      break;
    }
  }
  if (Spin >= VTX_SPI_POLL_LIMIT) {
    return VTX_ROM_READ_REFUSED_SPI_TIMEOUT;
  }
  if ((Status & VTX_SPIS_FCERR) != 0) {
    Io->MemWrite16 (
      SpiBar + VTX_SPI_REG_SPIS,
      (UINT16)((Status & VTX_SPIS_RESERVED) | VTX_SPIS_FCERR)
      );
    return VTX_ROM_READ_REFUSED_SPI_ERROR;
  }

  //
  // 6. SPID0..N holds the bytes the controller shifted in.
  //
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

STATIC
VTX_ROM_READ_STATUS
VtxReadProbeTop (
  IN  CONST VTX_ROM_READ_IO  *Io,
  IN  UINT32                 SpiBar,
  IN  UINT32                 OpcodeIndex,
  IN  UINT32                 Size,
  OUT UINT8                  *Probe,
  OUT UINT32                 *Cycles
  )
{
  return VtxSpiReadBlock (
           Io,
           SpiBar,
           OpcodeIndex,
           Size - 0x20u,
           Probe,
           32,
           Cycles
           );
}

/**
  Rung 1: read the flash through the ICH7 legacy SPI port.

  The size is not discoverable from a register this code trusts, so each
  candidate is probed at its top first (one 32-byte cycle); only a candidate
  whose marker validates is read in full.  The original 1/2/4/8 MiB ladder is
  kept for this rung.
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
  static CONST UINT32  Masks[4] = {
    VTX_ROM_READ_SIZE_1M, VTX_ROM_READ_SIZE_2M,
    VTX_ROM_READ_SIZE_4M, VTX_ROM_READ_SIZE_8M
  };
  UINT32               Rcba;
  UINT32               SpiBar;
  UINT32               OpMenuLow;
  UINT32               OpMenuHigh;
  UINT64               OpMenu;
  UINT32               OpcodeIndex;
  UINT32               Index;
  UINT32               Size;
  UINT32               Offset;
  UINT32               Cycles;
  UINT8                Probe[32];
  VTX_ROM_READ_STATUS  Status;

  Rcba                            = Io->PciRead32 (0, 0x1F, 0, 0xF0) & 0xFFFFC000u;
  SpiBar                          = Rcba + VTX_SPI_OFFSET;
  Result->Rcba                    = Rcba;
  Result->SpiBar                  = SpiBar;
  Result->PciBar                  = Rcba;
  Result->PciVendorId             = (UINT16)(Io->PciRead32 (0, 0x1F, 0, 0x00) & 0xFFFFu);
  Result->PciDeviceId             = (UINT16)((Io->PciRead32 (0, 0x1F, 0, 0x00) >> 16) & 0xFFFFu);
  Result->ChipsetBus              = 0;
  Result->ChipsetDevice           = 0x1F;
  Result->ChipsetFunction         = 0;
  Result->BarBus                  = 0;
  Result->BarDevice               = 0x1F;
  Result->BarFunction             = 0;
  Result->BarVendorId             = Result->PciVendorId;
  Result->BarDeviceId             = Result->PciDeviceId;

  //
  // A plausible RCBA is 16 KiB aligned and inside MMIO space.  A zero or
  // misaligned value means there is no ICH7 here (or firmware cleared it), and
  // writing there would land in DRAM: refuse before the first register write.
  //
  if ((Rcba == 0) || ((Rcba & 0x3FFFu) != 0) || (SpiBar < 0x80000000u)) {
    VtxReadDeny (Result, VTX_ROM_READ_REFUSED_BAR, VTX_ROM_READ_RUNG_ICH7);
    Result->Detail[0] = 0;
    VtxReadDetailAppend (Result, "rcba=0x");
    VtxReadDetailHex (Result, Rcba, 8);
    VtxReadDetailAppend (Result, " not a 16K-aligned MMIO address");
    return FALSE;
  }

  //
  // Find READ (0x03) in the controller's OPMENU.  Never reprogram it: that is
  // a protected configuration write, and a read-only reader has no business
  // doing it.  The slot is not fixed: the reset menu has 0x03 at slot 2 and
  // flashrom's programmed table has it at slot 1, so finding it by value is
  // the only rule that is true in both states.  If it is absent, refuse
  // instead of selecting a slot that might be an erase entry.
  //
  OpMenuLow  = Io->MemRead32 (SpiBar + VTX_SPI_REG_OPMENU);
  OpMenuHigh = Io->MemRead32 (SpiBar + VTX_SPI_REG_OPMENU + 4);
  OpMenu     = (UINT64)OpMenuLow | ((UINT64)OpMenuHigh << 32);
  OpcodeIndex = 0xFFFFFFFFu;
  for (Index = 0; Index < 8; Index++) {
    if (((OpMenu >> (8 * Index)) & 0xFFu) == 0x03u) {
      OpcodeIndex = Index;
      break;
    }
  }
  if (OpcodeIndex == 0xFFFFFFFFu) {
    VtxReadDeny (Result, VTX_ROM_READ_REFUSED_SPI_DISABLED, VTX_ROM_READ_RUNG_ICH7);
    Result->Detail[0] = 0;
    VtxReadDetailAppend (Result, "opmenu=0x");
    VtxReadDetailHex (Result, OpMenuLow, 8);
    VtxReadDetailHex (Result, OpMenuHigh, 8);
    VtxReadDetailAppend (Result, " has no READ (0x03) slot");
    return FALSE;
  }

  for (Index = 0; Index < 4; Index++) {
    Size = Sizes[Index];
    if (Size > BufferSize) {
      continue;
    }
    Result->SizesTried |= Masks[Index];
    Cycles = 0;

    Status = VtxReadProbeTop (Io, SpiBar, OpcodeIndex, Size, Probe, &Cycles);
    if (Status != VTX_ROM_READ_OK) {
      VtxReadDeny (Result, Status, VTX_ROM_READ_RUNG_ICH7);
      Result->SpiCycles = Cycles;
      Result->Detail[0] = 0;
      VtxReadDetailAppend (Result, "probe size=0x");
      VtxReadDetailHex (Result, Size, 8);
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
      Status = VtxSpiReadBlock (
                 Io,
                 SpiBar,
                 OpcodeIndex,
                 Offset,
                 Buffer + Offset,
                 Chunk,
                 &Cycles
                 );
      if (Status != VTX_ROM_READ_OK) {
        VtxReadDeny (Result, Status, VTX_ROM_READ_RUNG_ICH7);
        Result->SpiCycles = Cycles;
        Result->Detail[0] = 0;
        VtxReadDetailAppend (Result, "read offset=0x");
        VtxReadDetailHex (Result, Offset, 8);
        return FALSE;
      }
    }
    if (!VtxReadMarkerAt (Buffer + Size - 0x20u)) {
      continue;
    }

    Result->Status    = VTX_ROM_READ_OK;
    Result->Rung      = VTX_ROM_READ_RUNG_ICH7;
    Result->RomSize   = Size;
    Result->FlashBase = 0;
    Result->ProbeSize = Size;
    Result->SpiCycles = Cycles;
    Result->Reason    = VtxRomReadStatusName (VTX_ROM_READ_OK);
    Result->Detail[0] = 0;
    VtxReadDetailId (Result, "ICH7", Result->PciVendorId, Result->PciDeviceId);
    VtxReadDetailAppend (Result, " rcba=0x");
    VtxReadDetailHex (Result, Rcba, 8);
    VtxReadDetailAppend (Result, " opmenu#");
    VtxReadDetailHex (Result, OpcodeIndex, 1);
    VtxReadDetailAppend (Result, " size=0x");
    VtxReadDetailHex (Result, Size, 8);
    return TRUE;
  }

  VtxReadDeny (Result, VTX_ROM_READ_REFUSED_RUNG1, VTX_ROM_READ_RUNG_ICH7);
  Result->Detail[0] = 0;
  VtxReadDetailSizes (Result, Result->SizesTried);
  VtxReadDetailAppend (Result, " no ICH7 image");
  return FALSE;
}

/* ------------------------------------------------------------------------- */
/* Rung 2: AMD SB                                                            */
/* ------------------------------------------------------------------------- */
/**
  Wait for ExecuteOpCode to be clear before touching the command registers.
  flashrom does not perform this first wait, but starting a cycle on top of a
  stale one is the one way a read-only reader could issue a command it did not
  construct; a timeout here is a refusal, not a write.
**/
STATIC
VTX_ROM_READ_STATUS
VtxAmdWaitIdle (
  IN CONST VTX_ROM_READ_IO  *Io,
  IN UINT32                 AmdBar
  )
{
  UINT32  Spin;

  for (Spin = 0; Spin < VTX_SPI_POLL_LIMIT; Spin++) {
    if ((Io->MemRead8 (AmdBar + VTX_AMD_REG_CONTROL) & VTX_AMD_CNTRL_EXECUTE) == 0) {
      return VTX_ROM_READ_OK;
    }
  }
  return VTX_ROM_READ_REFUSED_SPI_TIMEOUT;
}

/**
  Reset the AMD FIFO pointer: set FifoPtrClr (SPI_Cntrl0 bit 20, BAR+0x02
  bit 4) and wait for the FifoPtr field (BAR+0x0D bits 2:0) to read zero.
  Same loop as flashrom/sb600spi.c:reset_internal_fifo_pointer(), with a
  timeout added.
**/
STATIC
VTX_ROM_READ_STATUS
VtxAmdResetFifo (
  IN CONST VTX_ROM_READ_IO  *Io,
  IN UINT32                 AmdBar
  )
{
  UINT32  Spin;

  Io->MemWrite8 (
       AmdBar + VTX_AMD_REG_CONTROL,
       (UINT8)(Io->MemRead8 (AmdBar + VTX_AMD_REG_CONTROL) | VTX_AMD_CNTRL_FIFO_CLR)
       );
  for (Spin = 0; Spin < VTX_SPI_POLL_LIMIT; Spin++) {
    if ((Io->MemRead8 (AmdBar + VTX_AMD_REG_FIFOPTR) & 0x07u) == 0) {
      return VTX_ROM_READ_OK;
    }
  }
  return VTX_ROM_READ_REFUSED_SPI_TIMEOUT;
}

/**
  Read one AMD cycle of at most 8 bytes.

  This follows flashrom/sb600spi.c:sb600_spi_send_command() step for step:
  opcode byte, Rx/Tx count byte, FIFO reset, three address bytes into the
  FIFO, execute, wait for ExecuteOpCode to self-clear, reset the pointer, skip
  the three bytes we sent, read the response, and verify that the controller
  still reports the counts we wrote.  The opcode is a literal 0x03 and the code
  refuses to take a length outside the 8-byte FIFO.

  Nothing here writes a 32-bit value to BAR+0x00.  The opcode is written as a
  byte, because SPI_Cntrl0's bits 22/23 (SpiAccessMacRomEn /
  SpiHostAccessRomEn) are clear-once protection bits: masking or rewriting the
  dword could clear them permanently.  See the AMD SB700/710/750 RRG 3.1.3.
**/
STATIC
VTX_ROM_READ_STATUS
VtxAmdReadBlock (
  IN  CONST VTX_ROM_READ_IO  *Io,
  IN  UINT32                 AmdBar,
  IN  UINT32                 FlashOffset,
  OUT UINT8                  *Data,
  IN  UINT32                 Length,
  OUT UINT32                 *Cycles
  )
{
  UINT32               Spin;
  UINT32               Index;
  UINT8                ReadWrite;
  VTX_ROM_READ_STATUS  Status;

  if ((Length == 0) || (Length > VTX_AMD_FIFO_SIZE)) {
    return VTX_ROM_READ_REFUSED_SPI_ERROR;
  }

  Status = VtxAmdWaitIdle (Io, AmdBar);
  if (Status != VTX_ROM_READ_OK) {
    return Status;
  }

  Io->MemWrite8 (AmdBar + VTX_AMD_REG_CNTRL0, VTX_AMD_OPCODE_READ);
  ReadWrite = (UINT8)((Length << 4) | 3u);
  Io->MemWrite8 (AmdBar + VTX_AMD_REG_RWCOUNT, ReadWrite);

  Status = VtxAmdResetFifo (Io, AmdBar);
  if (Status != VTX_ROM_READ_OK) {
    return Status;
  }

  //
  // The three address bytes are the first TxByteCount bytes; the FIFO port is
  // BAR+0x0C (SPI_Cntrl1 bits 7:0).
  //
  Io->MemWrite8 (AmdBar + VTX_AMD_REG_FIFO, (UINT8)((FlashOffset >> 16) & 0xFFu));
  Io->MemWrite8 (AmdBar + VTX_AMD_REG_FIFO, (UINT8)((FlashOffset >> 8) & 0xFFu));
  Io->MemWrite8 (AmdBar + VTX_AMD_REG_FIFO, (UINT8)(FlashOffset & 0xFFu));
  if ((Io->MemRead8 (AmdBar + VTX_AMD_REG_FIFOPTR) & 0x07u) != 3u) {
    return VTX_ROM_READ_REFUSED_SPI_ERROR;
  }

  Status = VtxAmdResetFifo (Io, AmdBar);
  if (Status != VTX_ROM_READ_OK) {
    return Status;
  }

  //
  // ExecuteOpCode is bit 16 of SPI_Cntrl0, i.e. bit 0 of the BAR+0x02 byte.
  // Write 1 to start; hardware clears it when the cycle is complete.
  //
  Io->MemWrite8 (
       AmdBar + VTX_AMD_REG_CONTROL,
       (UINT8)(Io->MemRead8 (AmdBar + VTX_AMD_REG_CONTROL) | VTX_AMD_CNTRL_EXECUTE)
       );
  for (Spin = 0; Spin < VTX_SPI_POLL_LIMIT; Spin++) {
    if ((Io->MemRead8 (AmdBar + VTX_AMD_REG_CONTROL) & VTX_AMD_CNTRL_EXECUTE) == 0) {
      break;
    }
  }
  if (Spin >= VTX_SPI_POLL_LIMIT) {
    return VTX_ROM_READ_REFUSED_SPI_TIMEOUT;
  }
  if ((Io->MemRead8 (AmdBar + VTX_AMD_REG_FIFOPTR) & 0x07u) !=
      ((3u + Length) & 0x07u))
  {
    return VTX_ROM_READ_REFUSED_SPI_ERROR;
  }

  //
  // Reset the pointer, skip the address bytes we sent, then read the response.
  // The FIFO is an 8-byte ring: for an 8-byte read the response wraps over the
  // address bytes, which is exactly what the hardware does and why the skip
  // order matters.
  //
  Status = VtxAmdResetFifo (Io, AmdBar);
  if (Status != VTX_ROM_READ_OK) {
    return Status;
  }
  for (Index = 0; Index < 3; Index++) {
    (VOID)Io->MemRead8 (AmdBar + VTX_AMD_REG_FIFO);
  }
  if ((Io->MemRead8 (AmdBar + VTX_AMD_REG_FIFOPTR) & 0x07u) != 3u) {
    return VTX_ROM_READ_REFUSED_SPI_ERROR;
  }
  for (Index = 0; Index < Length; Index++) {
    Data[Index] = Io->MemRead8 (AmdBar + VTX_AMD_REG_FIFO);
  }
  if ((Io->MemRead8 (AmdBar + VTX_AMD_REG_FIFOPTR) & 0x07u) !=
      ((3u + Length) & 0x07u))
  {
    return VTX_ROM_READ_REFUSED_SPI_ERROR;
  }

  //
  // flashrom checks this too: if the controller changed our count byte,
  // somebody else is talking to the flash and the data cannot be trusted.
  //
  if (Io->MemRead8 (AmdBar + VTX_AMD_REG_RWCOUNT) != ReadWrite) {
    return VTX_ROM_READ_REFUSED_SPI_ERROR;
  }

  (*Cycles)++;
  return VTX_ROM_READ_OK;
}

STATIC
VTX_ROM_READ_STATUS
VtxAmdReadTop (
  IN  CONST VTX_ROM_READ_IO  *Io,
  IN  UINT32                 AmdBar,
  IN  UINT32                 Size,
  OUT UINT8                  *Probe,
  OUT UINT32                 *Cycles
  )
{
  UINT32               Offset;
  UINT32               Chunk;
  VTX_ROM_READ_STATUS  Status;

  for (Offset = 0; Offset < 32u; Offset += VTX_AMD_FIFO_SIZE) {
    Chunk = 32u - Offset;
    if (Chunk > VTX_AMD_FIFO_SIZE) {
      Chunk = VTX_AMD_FIFO_SIZE;
    }
    Status = VtxAmdReadBlock (
               Io,
               AmdBar,
               Size - 0x20u + Offset,
               Probe + Offset,
               Chunk,
               Cycles
               );
    if (Status != VTX_ROM_READ_OK) {
      return Status;
    }
  }
  return VTX_ROM_READ_OK;
}

/**
  Does the SMBus companion at 0:0x14.0 route its pins to SPI?

  flashrom/sb600spi.c checks this before enabling SPI: in SMBus config bytes
  0xAB (GPIO11/SPI_DO, GPIO12/SPI_DI), 0x83 (GPIO32/SPI_CS; GPIO31/HOLD is
  filtered out because some boards do not use HOLD#) and 0xA7 (GPIO47/SPI_CLK),
  a set bit means the pin is GPIO, so the SPI ROM is not reachable.  Refusing
  here is safer than issuing cycles to a bus that is not connected.
**/
STATIC
BOOLEAN
VtxAmdSpiPinsMuxed (
  IN CONST VTX_ROM_READ_IO  *Io
  )
{
  UINT8  Value;

  Value = Io->PciRead8 (0, VTX_AMD_PCI_DEV, 0, 0xAB);
  if ((Value & 0xC0u) != 0) {
    return FALSE;
  }
  Value = Io->PciRead8 (0, VTX_AMD_PCI_DEV, 0, 0x83);
  if ((Value & 0x80u) != 0) {
    return FALSE;
  }
  Value = Io->PciRead8 (0, VTX_AMD_PCI_DEV, 0, 0xA7);
  if ((Value & 0x40u) != 0) {
    return FALSE;
  }
  return TRUE;
}

/**
  Rung 2: AMD SB600/SB700/710/750/SB800/810/850.

  The controller is at PCI 0:0x14.3 (flashrom sb600spi.c:sb600_probe_spi()
  gets the BAR from config 0xA0).  Before touching it we check the same
  preconditions flashrom checks: the 1002:4385 SMBus companion exists, its GPIO
  straps route the pins to SPI, and SPI_Cntrl0 still enables host and MAC
  access to the ROM (bits 22 and 23 are clear-once protection bits; if either
  is clear, the host may not access the BIOS half and a read cycle is
  pointless).  On 0x439d we also require SpiRomEnable (config 0xA0 bit 1),
  which the SB700/710/750 RRG defines as the SPI ROM enable.

  Sizes are probed 512 KiB/1/2/4 MiB by the top-of-image marker, because the
  controller has no size register this code trusts.
**/
STATIC
BOOLEAN
VtxReadRung2 (
  IN  CONST VTX_ROM_READ_IO  *Io,
  OUT UINT8                  *Buffer,
  IN  UINT32                 BufferSize,
  OUT VTX_ROM_READ_RESULT    *Result
  )
{
  static CONST UINT32  Sizes[4] = { 0x80000u, 0x100000u, 0x200000u, 0x400000u };
  static CONST UINT32  Masks[4] = {
    VTX_ROM_READ_SIZE_512K, VTX_ROM_READ_SIZE_1M,
    VTX_ROM_READ_SIZE_2M,   VTX_ROM_READ_SIZE_4M
  };
  UINT32               BarRaw;
  UINT32               AmdBar;
  UINT32               Control;
  UINT32               Index;
  UINT32               Size;
  UINT32               Offset;
  UINT32               Cycles;
  UINT8                Probe[32];
  UINT32               SmbusId;
  CONST CHAR8          *Generation;
  VTX_ROM_READ_STATUS  Status;

  Result->SizesTried = 0;
  Generation         = "SB6xx";

  //
  // FCH generations (0x780e/0x790e) use the SPI100 register set, which this
  // backend does not implement and which is outside the K8/K10 target.  Refuse
  // by name instead of driving the legacy offsets at an incompatible core.
  //
  if (VtxReadIsAmdFch (Result->PciDeviceId)) {
    VtxReadDeny (Result, VTX_ROM_READ_REFUSED_UNSUPPORTED, VTX_ROM_READ_RUNG_AMD);
    Result->Detail[0] = 0;
    VtxReadDetailId (Result, "AMD FCH", Result->PciVendorId, Result->PciDeviceId);
    VtxReadDetailAppend (Result, " uses SPI100, not the SB legacy FIFO");
    return FALSE;
  }

  //
  // The SMBus companion carries the pin straps.  flashrom will not enable SPI
  // without it (sb600spi.c:"SMBus device not found. Not enabling SPI.").
  //
  SmbusId = Io->PciRead32 (0, VTX_AMD_PCI_DEV, 0, 0x00);
  if ((SmbusId == 0xFFFFFFFFu) ||
      ((UINT16)(SmbusId & 0xFFFFu) != 0x1002u) ||
      ((UINT16)((SmbusId >> 16) & 0xFFFFu) != 0x4385u))
  {
    VtxReadDeny (Result, VTX_ROM_READ_REFUSED_AMD_NO_SMBUS, VTX_ROM_READ_RUNG_AMD);
    Result->Detail[0] = 0;
    VtxReadDetailId (Result, "AMD LPC", Result->PciVendorId, Result->PciDeviceId);
    VtxReadDetailAppend (Result, " but 14.0 is not 1002:4385");
    return FALSE;
  }

  //
  // Record the SB generation the way flashrom's determine_generation() does;
  // both sub-generations use the same legacy FIFO, so this is for the log.
  //
  if (Result->PciDeviceId == 0x439D) {
    UINT8  Revision;

    Revision = Io->PciRead8 (0, VTX_AMD_PCI_DEV, 0, 0x08);
    if ((Revision >= 0x39u) && (Revision <= 0x3Du)) {
      Generation = "SB7xx";
    } else if ((Revision >= 0x40u) && (Revision <= 0x42u)) {
      Generation = "SB8xx";
    } else {
      Generation = "SB7xx/8xx-rev?";
    }
  }

  if (!VtxAmdSpiPinsMuxed (Io)) {
    VtxReadDeny (Result, VTX_ROM_READ_REFUSED_SPI_DISABLED, VTX_ROM_READ_RUNG_AMD);
    Result->Detail[0] = 0;
    VtxReadDetailAppend (Result, "AMD SMBus straps route a pin to GPIO, not SPI");
    return FALSE;
  }

  //
  // SPI Base_Addr (config 0xA0) bits 31:5.  The low five bits are flags, not
  // address; masking them is the same operation flashrom does.  0xffffffff is
  // flashrom's marker for "ROM Armor is possibly active".
  //
  BarRaw = Io->PciRead32 (0, VTX_AMD_PCI_DEV, VTX_AMD_PCI_FN, VTX_AMD_REG_BAR);
  if (BarRaw == 0xFFFFFFFFu) {
    VtxReadDeny (Result, VTX_ROM_READ_REFUSED_BAR, VTX_ROM_READ_RUNG_AMD);
    Result->Detail[0] = 0;
    VtxReadDetailAppend (Result, "SPI BAR at 14.3 A0 is 0xFFFFFFFF (ROM Armor?)");
    return FALSE;
  }
  AmdBar          = BarRaw & VTX_AMD_BAR_MASK;
  Result->PciBar  = AmdBar;
  Result->BarBus  = 0;
  Result->BarDevice = VTX_AMD_PCI_DEV;
  Result->BarFunction = VTX_AMD_PCI_FN;
  if ((AmdBar == 0) || (AmdBar < 0x80000000u)) {
    VtxReadDeny (Result, VTX_ROM_READ_REFUSED_BAR, VTX_ROM_READ_RUNG_AMD);
    Result->Detail[0] = 0;
    VtxReadDetailAppend (Result, "SPI BAR 0x");
    VtxReadDetailHex (Result, AmdBar, 8);
    VtxReadDetailAppend (Result, " is not MMIO");
    return FALSE;
  }

  //
  // On SB700 and later, config 0xA0 bit 1 SpiRomEnable must be set.  flashrom
  // only logs it; refusing is stricter, but a read with the interface disabled
  // can only time out or produce noise.
  //
  if ((Result->PciDeviceId == 0x439D) && ((BarRaw & 0x02u) == 0)) {
    VtxReadDeny (Result, VTX_ROM_READ_REFUSED_SPI_DISABLED, VTX_ROM_READ_RUNG_AMD);
    Result->Detail[0] = 0;
    VtxReadDetailAppend (Result, "SpiRomEnable=0 at config 14.3 A0");
    return FALSE;
  }

  //
  // SPI_Cntrl0 bits 22/23.  flashrom errors out when either is clear
  // ("prohibits full access"); the RRG calls them clear-once protection bits.
  // Read first, write nothing if they say no.
  //
  Control = Io->MemRead32 (AmdBar + VTX_AMD_REG_CNTRL0);
  if ((Control & VTX_AMD_CNTRL0_ACCESS_BOTH) != VTX_AMD_CNTRL0_ACCESS_BOTH) {
    VtxReadDeny (Result, VTX_ROM_READ_REFUSED_SPI_DISABLED, VTX_ROM_READ_RUNG_AMD);
    Result->Detail[0] = 0;
    VtxReadDetailAppend (Result, "SPI_Cntrl0=0x");
    VtxReadDetailHex (Result, Control, 8);
    VtxReadDetailAppend (Result, " host/MAC ROM access disabled");
    return FALSE;
  }

  for (Index = 0; Index < 4; Index++) {
    Size = Sizes[Index];
    if (Size > BufferSize) {
      continue;
    }
    Result->SizesTried |= Masks[Index];
    Cycles = 0;

    Status = VtxAmdReadTop (Io, AmdBar, Size, Probe, &Cycles);
    if (Status != VTX_ROM_READ_OK) {
      VtxReadDeny (Result, Status, VTX_ROM_READ_RUNG_AMD);
      Result->SpiCycles = Cycles;
      Result->Detail[0] = 0;
      VtxReadDetailAppend (Result, "probe size=0x");
      VtxReadDetailHex (Result, Size, 8);
      return FALSE;
    }
    if (!VtxReadMarkerAt (Probe)) {
      continue;
    }

    for (Offset = 0; Offset < Size; Offset += VTX_AMD_FIFO_SIZE) {
      UINT32  Chunk;

      Chunk = Size - Offset;
      if (Chunk > VTX_AMD_FIFO_SIZE) {
        Chunk = VTX_AMD_FIFO_SIZE;
      }
      Status = VtxAmdReadBlock (
                 Io,
                 AmdBar,
                 Offset,
                 Buffer + Offset,
                 Chunk,
                 &Cycles
                 );
      if (Status != VTX_ROM_READ_OK) {
        VtxReadDeny (Result, Status, VTX_ROM_READ_RUNG_AMD);
        Result->SpiCycles = Cycles;
        Result->Detail[0] = 0;
        VtxReadDetailAppend (Result, "read offset=0x");
        VtxReadDetailHex (Result, Offset, 8);
        return FALSE;
      }
    }
    if (!VtxReadMarkerAt (Buffer + Size - 0x20u)) {
      continue;
    }

    Result->Status    = VTX_ROM_READ_OK;
    Result->Rung      = VTX_ROM_READ_RUNG_AMD;
    Result->RomSize   = Size;
    Result->FlashBase = 0;
    Result->ProbeSize = Size;
    Result->SpiCycles = Cycles;
    Result->Reason    = VtxRomReadStatusName (VTX_ROM_READ_OK);
    Result->Detail[0] = 0;
    VtxReadDetailId (Result, "AMD", Result->PciVendorId, Result->PciDeviceId);
    VtxReadDetailAppend (Result, " ");
    VtxReadDetailAppend (Result, Generation);
    VtxReadDetailAppend (Result, " bar=0x");
    VtxReadDetailHex (Result, AmdBar, 8);
    VtxReadDetailAppend (Result, " size=0x");
    VtxReadDetailHex (Result, Size, 8);
    VtxReadDetailAppend (Result, " cycles=0x");
    VtxReadDetailHex (Result, Cycles, 8);
    return TRUE;
  }

  VtxReadDeny (Result, VTX_ROM_READ_REFUSED_RUNG2, VTX_ROM_READ_RUNG_AMD);
  Result->Detail[0] = 0;
  VtxReadDetailSizes (Result, Result->SizesTried);
  VtxReadDetailAppend (Result, " no AMD image");
  return FALSE;
}

/* ------------------------------------------------------------------------- */
/* Rung 3: nVidia MCP bit-bang                                               */
/* ------------------------------------------------------------------------- */
/**
  Ask the MCP for the SPI bus and wait for GRANT (bit 8 of the 16-bit GPIO
  value).  This is the handshake in flashrom/mcp6x_spi.c:
  mcp6x_request_spibus().  The GPIO byte is read first so the other output bits
  are preserved; only REQUEST is changed.
**/
STATIC
VTX_ROM_READ_STATUS
VtxNvRequestBus (
  IN  CONST VTX_ROM_READ_IO  *Io,
  IN  UINT32                 NvBar,
  OUT UINT8                  *State
  )
{
  UINT32  Spin;

  *State = Io->MemRead8 (NvBar + VTX_NV_GPIO);
  Io->MemWrite8 (NvBar + VTX_NV_GPIO, (UINT8)(*State | VTX_NV_GPIO_REQUEST));
  for (Spin = 0; Spin < VTX_NV_POLL_LIMIT; Spin++) {
    if ((Io->MemRead16 (NvBar + VTX_NV_GPIO) & VTX_NV_GPIO_GRANT) != 0) {
      *State = Io->MemRead8 (NvBar + VTX_NV_GPIO);
      return VTX_ROM_READ_OK;
    }
  }
  return VTX_ROM_READ_REFUSED_NV_NO_GRANT;
}

STATIC
VOID
VtxNvReleaseBus (
  IN CONST VTX_ROM_READ_IO  *Io,
  IN UINT32                 NvBar
  )
{
  UINT8  State;

  State = Io->MemRead8 (NvBar + VTX_NV_GPIO);
  Io->MemWrite8 (NvBar + VTX_NV_GPIO, (UINT8)(State & ~VTX_NV_GPIO_REQUEST));
}

/**
  Put CS# high and SCK/MOSI low once, the same idle state
  register_spi_bitbang_master() establishes right after it registers the
  master.  Request/release are paired so the bus is not held.
**/
STATIC
VTX_ROM_READ_STATUS
VtxNvBusInit (
  IN CONST VTX_ROM_READ_IO  *Io,
  IN UINT32                 NvBar
  )
{
  UINT8                State;
  VTX_ROM_READ_STATUS  Status;

  Status = VtxNvRequestBus (Io, NvBar, &State);
  if (Status != VTX_ROM_READ_OK) {
    return Status;
  }
  State = (UINT8)((State | VTX_NV_GPIO_CS) &
                  (UINT8)~(VTX_NV_GPIO_SCK | VTX_NV_GPIO_MOSI));
  Io->MemWrite8 (NvBar + VTX_NV_GPIO, State);
  VtxNvReleaseBus (Io, NvBar);
  return VTX_ROM_READ_OK;
}

/**
  One SPI bit, mode 0, MSB first: put MOSI on the wire with SCK low, then raise
  SCK.  bitbang_spi.c:bitbang_spi_write_byte() does exactly this order.
**/
STATIC
VOID
VtxNvWriteBit (
  IN CONST VTX_ROM_READ_IO  *Io,
  IN UINT32                 NvBar,
  IN OUT UINT8              *State,
  IN UINT8                  Bit
  )
{
  *State = (UINT8)((*State & (UINT8)~(VTX_NV_GPIO_SCK | VTX_NV_GPIO_MOSI)) |
                   (Bit ? VTX_NV_GPIO_MOSI : 0));
  Io->MemWrite8 (NvBar + VTX_NV_GPIO, *State);
  *State = (UINT8)(*State | VTX_NV_GPIO_SCK);
  Io->MemWrite8 (NvBar + VTX_NV_GPIO, *State);
}

/**
  One SPI read bit: lower SCK, raise it, then sample MISO - the sample point of
  bitbang_spi.c:bitbang_spi_read_byte() (set SCK high, then get MISO).
**/
STATIC
UINT8
VtxNvReadBit (
  IN CONST VTX_ROM_READ_IO  *Io,
  IN UINT32                 NvBar,
  IN OUT UINT8              *State
  )
{
  *State = (UINT8)(*State & (UINT8)~VTX_NV_GPIO_SCK);
  Io->MemWrite8 (NvBar + VTX_NV_GPIO, *State);
  *State = (UINT8)(*State | VTX_NV_GPIO_SCK);
  Io->MemWrite8 (NvBar + VTX_NV_GPIO, *State);
  return (UINT8)((Io->MemRead8 (NvBar + VTX_NV_GPIO) & VTX_NV_GPIO_MISO) != 0);
}

STATIC
VOID
VtxNvWriteByte (
  IN CONST VTX_ROM_READ_IO  *Io,
  IN UINT32                 NvBar,
  IN OUT UINT8              *State,
  IN UINT8                  Value
  )
{
  UINT32  Bit;

  for (Bit = 0; Bit < 8; Bit++) {
    VtxNvWriteBit (Io, NvBar, State, (UINT8)((Value >> (7 - Bit)) & 1u));
  }
}

STATIC
UINT8
VtxNvReadByte (
  IN CONST VTX_ROM_READ_IO  *Io,
  IN UINT32                 NvBar,
  IN OUT UINT8              *State
  )
{
  UINT32  Bit;
  UINT8   Value;

  Value = 0;
  for (Bit = 0; Bit < 8; Bit++) {
    Value = (UINT8)((Value << 1) | VtxNvReadBit (Io, NvBar, State));
  }
  return Value;
}

/**
  Read up to VTX_NV_BLOCK bytes: request the bus, assert CS#, send opcode 0x03
  and three address bytes, read, deassert CS#, release the bus.  There is no
  status or FIFO on this interface; a wrong bus or a wrong opcode cannot be
  reported by hardware, which is why the marker probe is the only gate and why
  the opcode here is a literal.
**/
STATIC
VTX_ROM_READ_STATUS
VtxNvReadBlock (
  IN  CONST VTX_ROM_READ_IO  *Io,
  IN  UINT32                 NvBar,
  IN  UINT32                 FlashOffset,
  OUT UINT8                  *Data,
  IN  UINT32                 Length,
  OUT UINT32                 *Cycles
  )
{
  UINT32               Index;
  UINT8                State;
  VTX_ROM_READ_STATUS  Status;

  if ((Length == 0) || (Length > VTX_NV_BLOCK)) {
    return VTX_ROM_READ_REFUSED_SPI_ERROR;
  }

  Status = VtxNvRequestBus (Io, NvBar, &State);
  if (Status != VTX_ROM_READ_OK) {
    return Status;
  }

  //
  // CS# is bit 1 and is active low.  SCK/MOSI start low.
  //
  State = (UINT8)(State & (UINT8)~(VTX_NV_GPIO_CS | VTX_NV_GPIO_SCK | VTX_NV_GPIO_MOSI));
  Io->MemWrite8 (NvBar + VTX_NV_GPIO, State);

  VtxNvWriteByte (Io, NvBar, &State, VTX_NV_OPCODE_READ);
  VtxNvWriteByte (Io, NvBar, &State, (UINT8)((FlashOffset >> 16) & 0xFFu));
  VtxNvWriteByte (Io, NvBar, &State, (UINT8)((FlashOffset >> 8) & 0xFFu));
  VtxNvWriteByte (Io, NvBar, &State, (UINT8)(FlashOffset & 0xFFu));
  for (Index = 0; Index < Length; Index++) {
    Data[Index] = VtxNvReadByte (Io, NvBar, &State);
  }

  State = (UINT8)(State & (UINT8)~VTX_NV_GPIO_SCK);
  State = (UINT8)(State | VTX_NV_GPIO_CS);
  Io->MemWrite8 (NvBar + VTX_NV_GPIO, State);
  VtxNvReleaseBus (Io, NvBar);

  (*Cycles)++;
  return VTX_ROM_READ_OK;
}

/**
  Rung 3: nVidia MCP55/61/65/67/68/MCP78/MCP79/MCP89.

  The ISA bridge was found by ID during selection.  flashrom's
  enable_flash_mcp6x_7x() reads ISA config 0x8a bits 6:5; 0b10 means the flash
  is on SPI, anything else means LPC and the bit-bang must not be started.  The
  SMBus device (PCI class 0x0c05, vendor 0x10de) carries the 64 KiB MMIO BAR in
  config dword 0x74; its low 16 bits are not address, so the mask is ~0xffff,
  exactly as mcp6x_spi_init() does.
**/
STATIC
BOOLEAN
VtxReadRung3 (
  IN  CONST VTX_ROM_READ_IO  *Io,
  OUT UINT8                  *Buffer,
  IN  UINT32                 BufferSize,
  OUT VTX_ROM_READ_RESULT    *Result
  )
{
  static CONST UINT32  Sizes[4] = { 0x80000u, 0x100000u, 0x200000u, 0x400000u };
  static CONST UINT32  Masks[4] = {
    VTX_ROM_READ_SIZE_512K, VTX_ROM_READ_SIZE_1M,
    VTX_ROM_READ_SIZE_2M,   VTX_ROM_READ_SIZE_4M
  };
  UINT8                Strap;
  UINT8                Dev;
  UINT8                Fn;
  UINT32               Id;
  BOOLEAN              SmbusFound;
  UINT32               BarRaw;
  UINT32               NvBar;
  UINT32               Index;
  UINT32               Size;
  UINT32               Offset;
  UINT32               Cycles;
  UINT8                Probe[32];
  VTX_ROM_READ_STATUS  Status;

  Result->SizesTried = 0;

  //
  // ISA config 0x8a bits 6:5: 0b10 selects SPI.  The other values select LPC
  // (flashrom enable_flash_mcp6x_7x()).
  //
  Strap = Io->PciRead8 (
            Result->ChipsetBus,
            Result->ChipsetDevice,
            Result->ChipsetFunction,
            VTX_NV_ISA_STRAP
            );
  if (((Strap >> 5) & 0x03u) != VTX_NV_STRAP_SPI) {
    VtxReadDeny (Result, VTX_ROM_READ_REFUSED_NV_LPC_BOOT, VTX_ROM_READ_RUNG_NV);
    Result->Detail[0] = 0;
    VtxReadDetailAppend (Result, "ISA 0x8a=0x");
    VtxReadDetailHex (Result, Strap, 2);
    VtxReadDetailAppend (Result, " says LPC, not SPI");
    return FALSE;
  }

  //
  // Find the SMBus device by class, as flashrom does, but then insist on one
  // of the MCP IDs this reader was written for.
  //
  SmbusFound = FALSE;
  for (Dev = 0; (Dev < 32) && !SmbusFound; Dev++) {
    for (Fn = 0; Fn < 8; Fn++) {
      Id = Io->PciRead32 (0, Dev, Fn, 0x00);
      if (Id == 0xFFFFFFFFu) {
        continue;
      }
      if (((UINT16)(Id & 0xFFFFu) != 0x10DEu) ||
          (((Io->PciRead32 (0, Dev, Fn, 0x08) >> 16) & 0xFFFFu) != 0x0C05u))
      {
        continue;
      }
      Result->BarVendorId     = 0x10DEu;
      Result->BarDeviceId     = (UINT16)((Id >> 16) & 0xFFFFu);
      Result->BarBus          = 0;
      Result->BarDevice       = Dev;
      Result->BarFunction     = Fn;
      SmbusFound              = TRUE;
      break;
    }
  }
  if (!SmbusFound) {
    VtxReadDeny (Result, VTX_ROM_READ_REFUSED_NV_NO_SMBUS, VTX_ROM_READ_RUNG_NV);
    Result->Detail[0] = 0;
    VtxReadDetailId (Result, "nVidia ISA", Result->PciVendorId, Result->PciDeviceId);
    VtxReadDetailAppend (Result, " has no 10DE class 0C05 SMBus");
    return FALSE;
  }
  if (!VtxReadIsNvSmbus (Result->BarDeviceId)) {
    VtxReadDeny (Result, VTX_ROM_READ_REFUSED_NO_CHIPSET, VTX_ROM_READ_RUNG_NV);
    Result->Detail[0] = 0;
    VtxReadDetailId (Result, "unknown MCP SMBus", Result->BarVendorId, Result->BarDeviceId);
    return FALSE;
  }

  BarRaw = Io->PciRead32 (
             Result->BarBus,
             Result->BarDevice,
             Result->BarFunction,
             VTX_NV_REG_BAR
             );
  NvBar            = BarRaw & VTX_NV_BAR_MASK;
  Result->PciBar   = NvBar;
  if ((BarRaw == 0xFFFFFFFFu) || (NvBar == 0) || (NvBar < 0x80000000u)) {
    VtxReadDeny (Result, VTX_ROM_READ_REFUSED_BAR, VTX_ROM_READ_RUNG_NV);
    Result->Detail[0] = 0;
    VtxReadDetailAppend (Result, "MCP SMBus BAR 0x");
    VtxReadDetailHex (Result, NvBar, 8);
    VtxReadDetailAppend (Result, " is not a 64K MMIO BAR");
    return FALSE;
  }

  Status = VtxNvBusInit (Io, NvBar);
  if (Status != VTX_ROM_READ_OK) {
    VtxReadDeny (Result, Status, VTX_ROM_READ_RUNG_NV);
    Result->Detail[0] = 0;
    VtxReadDetailAppend (Result, "MCP bus init: no grant");
    return FALSE;
  }

  for (Index = 0; Index < 4; Index++) {
    Size = Sizes[Index];
    if (Size > BufferSize) {
      continue;
    }
    Result->SizesTried |= Masks[Index];
    Cycles = 0;

    Status = VtxNvReadBlock (Io, NvBar, Size - 0x20u, Probe, 32, &Cycles);
    if (Status != VTX_ROM_READ_OK) {
      VtxReadDeny (Result, Status, VTX_ROM_READ_RUNG_NV);
      Result->SpiCycles = Cycles;
      Result->Detail[0] = 0;
      VtxReadDetailAppend (Result, "probe size=0x");
      VtxReadDetailHex (Result, Size, 8);
      return FALSE;
    }
    if (!VtxReadMarkerAt (Probe)) {
      continue;
    }

    for (Offset = 0; Offset < Size; Offset += VTX_NV_BLOCK) {
      UINT32  Chunk;

      Chunk = Size - Offset;
      if (Chunk > VTX_NV_BLOCK) {
        Chunk = VTX_NV_BLOCK;
      }
      Status = VtxNvReadBlock (
                 Io,
                 NvBar,
                 Offset,
                 Buffer + Offset,
                 Chunk,
                 &Cycles
                 );
      if (Status != VTX_ROM_READ_OK) {
        VtxReadDeny (Result, Status, VTX_ROM_READ_RUNG_NV);
        Result->SpiCycles = Cycles;
        Result->Detail[0] = 0;
        VtxReadDetailAppend (Result, "read offset=0x");
        VtxReadDetailHex (Result, Offset, 8);
        return FALSE;
      }
    }
    if (!VtxReadMarkerAt (Buffer + Size - 0x20u)) {
      continue;
    }

    Result->Status    = VTX_ROM_READ_OK;
    Result->Rung      = VTX_ROM_READ_RUNG_NV;
    Result->RomSize   = Size;
    Result->FlashBase = 0;
    Result->ProbeSize = Size;
    Result->SpiCycles = Cycles;
    Result->Reason    = VtxRomReadStatusName (VTX_ROM_READ_OK);
    Result->Detail[0] = 0;
    VtxReadDetailId (Result, "nVidia", Result->PciVendorId, Result->PciDeviceId);
    VtxReadDetailId (Result, " mcp", Result->BarVendorId, Result->BarDeviceId);
    VtxReadDetailAppend (Result, " bar=0x");
    VtxReadDetailHex (Result, NvBar, 8);
    VtxReadDetailAppend (Result, " size=0x");
    VtxReadDetailHex (Result, Size, 8);
    VtxReadDetailAppend (Result, " cycles=0x");
    VtxReadDetailHex (Result, Cycles, 8);
    return TRUE;
  }

  VtxReadDeny (Result, VTX_ROM_READ_REFUSED_RUNG3, VTX_ROM_READ_RUNG_NV);
  Result->Detail[0] = 0;
  VtxReadDetailSizes (Result, Result->SizesTried);
  VtxReadDetailAppend (Result, " no MCP image");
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
      return "REFUSED_NO_KNOWN_SPI_CHIPSET";
    case VTX_ROM_READ_REFUSED_BAR:
      return "REFUSED_SPI_BAR_INVALID";
    case VTX_ROM_READ_REFUSED_SPI_DISABLED:
      return "REFUSED_SPI_CONTROLLER_DISABLED";
    case VTX_ROM_READ_REFUSED_AMD_NO_SMBUS:
      return "REFUSED_RUNG2_AMD_NO_SMBUS";
    case VTX_ROM_READ_REFUSED_UNSUPPORTED:
      return "REFUSED_UNSUPPORTED_SPI_GENERATION";
    case VTX_ROM_READ_REFUSED_SPI_TIMEOUT:
      return "REFUSED_SPI_TIMEOUT";
    case VTX_ROM_READ_REFUSED_SPI_ERROR:
      return "REFUSED_SPI_ERROR";
    case VTX_ROM_READ_REFUSED_NV_NO_SMBUS:
      return "REFUSED_RUNG3_NV_NO_SMBUS";
    case VTX_ROM_READ_REFUSED_NV_LPC_BOOT:
      return "REFUSED_RUNG3_NV_LPC_BOOT";
    case VTX_ROM_READ_REFUSED_NV_NO_GRANT:
      return "REFUSED_RUNG3_NV_NO_BUS_GRANT";
    case VTX_ROM_READ_REFUSED_RUNG1:
      return "REFUSED_RUNG1_NO_IMAGE";
    case VTX_ROM_READ_REFUSED_RUNG2:
      return "REFUSED_RUNG2_NO_IMAGE";
    case VTX_ROM_READ_REFUSED_RUNG3:
      return "REFUSED_RUNG3_NO_IMAGE";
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
  VTX_READ_BACKEND  Backend;

  if (Result == NULL) {
    return FALSE;
  }
  VtxReadZero (Result, sizeof (*Result));
  Result->Rung   = VTX_ROM_READ_RUNG_NONE;
  Result->Reason = VtxRomReadStatusName (VTX_ROM_READ_REFUSED_RUNG0);

  if ((Io == NULL) || (Io->PciRead8 == NULL) || (Io->PciRead32 == NULL) ||
      (Io->MemRead8 == NULL) || (Io->MemRead16 == NULL) || (Io->MemRead32 == NULL) ||
      (Io->MemWrite8 == NULL) || (Io->MemWrite16 == NULL) ||
      (Io->MemWrite32 == NULL) || (Buffer == NULL) || (BufferSize < 0x10000u))
  {
    VtxReadDeny (Result, VTX_ROM_READ_REFUSED_BUFFER, VTX_ROM_READ_RUNG_NONE);
    VtxReadDetailAppend (Result, "missing IO hook or buffer < 64K");
    return FALSE;
  }

  //
  // Rung 0 first: it writes nothing at all.  Only if it cannot produce a
  // plausible image does the ladder select a controller and touch a register.
  //
  if (VtxReadRung0 (Io, Buffer, BufferSize, Result)) {
    return TRUE;
  }

  Backend = VtxReadSelect (Io, Result);
  switch (Backend) {
    case VtxBackendIch7:
      return VtxReadRung1 (Io, Buffer, BufferSize, Result);
    case VtxBackendAmdSb:
      return VtxReadRung2 (Io, Buffer, BufferSize, Result);
    case VtxBackendNvMcp:
      return VtxReadRung3 (Io, Buffer, BufferSize, Result);
    default:
      VtxReadDeny (Result, VTX_ROM_READ_REFUSED_NO_CHIPSET, VTX_ROM_READ_RUNG_NONE);
      VtxReadDetailAppend (Result, "; no known SPI controller");
      return FALSE;
  }
}

#endif // VTX_ROM_READ_ENABLE
