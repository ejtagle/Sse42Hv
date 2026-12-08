/** @file
  VtxReadRom(): read the platform's flash image into a caller buffer.

  THIS IS THE ONE PART OF THE FEATURE THAT CANNOT BE TESTED HERE.

  It touches hardware: the flash alias in the last bytes of the 4 GiB address
  space, or the ICH7 legacy SPI controller.  Bochs (the only emulator in this
  tree) models neither, so a green emulator run would prove nothing - see
  docs/ROM_SELF_ANALYSIS.md section 6.  Its first execution is on the board.
  What is testable, and what CI does, is that it compiles warning-clean behind
  its build flag with no firmware headers (the platform is injected through
  VTX_ROM_READ_IO, so the module has no external dependency).

  THE LADDER (docs/ROM_SELF_ANALYSIS.md section 2.1)
  --------------------------------------------------
    rung 0   memory alias at 4 GiB - size, plain loads, no register writes.
             Probe 1/2/4/8 MiB by checking the marker that must sit at
             size-0x16 (AMIBIOSC) or the Award end marker at size-16/size-11.
    rung 1   ICH7 legacy SPI at RCBA + 0x3020: SPIS/SPIC/SPIA/SPID, opcode
             0x03 (READ), at most 64 bytes per cycle, status polling, timeout.
    never    the SMI path AFUDOS uses (docs/ROM_SELF_ANALYSIS.md section 1.5):
             it asks the firmware to do the read, so it is not an independent
             read, and this code never issues an SMI.

  READ-ONLY, IN THE STRICT SENSE
  ------------------------------
  Rung 0 issues loads only.  Rung 1 writes exactly three kinds of register:
  SPIA (the cycle address), SPIC (the cycle command) and SPIS (to clear the
  status bits our own read cycle set).  It never writes BIOS_CNTL (0:1F.0
  offset 0xDC, BIOSWE), never writes BBAR, never touches PBR0-2, and never
  emits a write/erase opcode (0x02, 0x06, 0xD8).  A failure is a hang or an
  FCERR bit, not a modified flash.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef VTX_ROM_READ_H_
#define VTX_ROM_READ_H_

#include "vtx_types.h"

typedef enum {
  VTX_ROM_READ_OK = 0,
  VTX_ROM_READ_REFUSED_BUFFER,      ///< the caller's buffer is too small
  VTX_ROM_READ_REFUSED_RUNG0,       ///< no candidate alias size validated
  VTX_ROM_READ_REFUSED_NO_CHIPSET,  ///< RCBA/SPIBAR not plausible (no ICH7)
  VTX_ROM_READ_REFUSED_SPI_TIMEOUT, ///< the SPI cycle never completed
  VTX_ROM_READ_REFUSED_SPI_ERROR,   ///< the SPI cycle completed with FCERR
  VTX_ROM_READ_REFUSED_RUNG1,       ///< the SPI read produced no valid image
  VTX_ROM_READ_STATUS_MAX
} VTX_ROM_READ_STATUS;

/**
  The platform, injected so this module has no firmware headers and no
  libc.  The firmware adapter implements these over PciRootBridgeIo / IoLib;
  the host compile check only needs them to exist as a type.

  Widths are explicit because the SPI registers are mixed: SPIS and SPIC are
  16-bit registers at +0x00 and +0x02, SPIA is 32-bit at +0x04.  A 32-bit write
  to SPIC would also write the first half of SPID, which is why there is a
  16-bit hook at all.

  None of these are ever used to write flash contents.  MemWrite16/MemWrite32
  are used only on the SPI controller's own cycle registers (SPIS/SPIC/SPIA),
  which is what makes a read cycle possible at all.
**/
typedef struct {
  UINT8   (*PciRead8)   (UINT8 Bus, UINT8 Device, UINT8 Function, UINT8 Register);
  UINT32  (*PciRead32)  (UINT8 Bus, UINT8 Device, UINT8 Function, UINT8 Register);
  UINT16  (*MemRead16)  (UINT32 Address);
  UINT32  (*MemRead32)  (UINT32 Address);
  VOID    (*MemWrite16) (UINT32 Address, UINT16 Value);
  VOID    (*MemWrite32) (UINT32 Address, UINT32 Value);
  VOID    (*IoWrite8)   (UINT16 Port, UINT8 Value);
  UINT8   (*IoRead8)    (UINT16 Port);
} VTX_ROM_READ_IO;

/**
  What happened, and on which rung.

  Rung is 0 for the memory alias, 1 for the ICH7 SPI port, and
  VTX_ROM_READ_RUNG_NONE when nothing was attempted successfully.  Reason is a
  static string, always ASCII, always non-NULL.
**/
typedef struct {
  VTX_ROM_READ_STATUS  Status;
  UINT32               Rung;
  UINT32               RomSize;      ///< bytes placed in the buffer
  UINT32               FlashBase;    ///< flat base address the image was read from
  UINT16               PciVendorId;  ///< 0:1F.0 vendor, for the log
  UINT16               PciDeviceId;  ///< 0:1F.0 device, for the log
  UINT32               Rcba;         ///< RCBA as read, masked
  UINT32               SpiBar;       ///< RCBA + 0x3020 (rung 1 only)
  UINT32               SpiCycles;    ///< read cycles issued (rung 1 only)
  UINT32               ProbeSize;    ///< the alias size that validated (rung 0)
  CONST CHAR8          *Reason;
} VTX_ROM_READ_RESULT;

#define VTX_ROM_READ_RUNG_NONE  0xFFFFFFFFu

/**
  Read the flash image into Buffer.

  Tries rung 0 then rung 1; every failure fills Result with a named status and
  the rung it failed on.  On success Result->RomSize is the image size and the
  caller should run VtxRomAnalyse over Buffer, which is the structural gate
  (docs/ROM_SELF_ANALYSIS.md section 2.4) - this function only checks the
  marker that makes a candidate size plausible.

  This function must be built with VTX_ROM_READ_ENABLE defined: the module is
  deliberately not part of any default build path until milestone 2 wires a
  platform adapter and the first on-hardware run has been done.

  @retval TRUE   Result->Status == VTX_ROM_READ_OK.
  @retval FALSE  Result->Reason names the failing rung.
**/
BOOLEAN
VtxReadRom (
  IN  CONST VTX_ROM_READ_IO     *Io,
  OUT UINT8                     *Buffer,
  IN  UINT32                    BufferSize,
  OUT VTX_ROM_READ_RESULT       *Result
  );

/**
  The static name of a status code (never NULL).
**/
CONST CHAR8 *
VtxRomReadStatusName (
  IN VTX_ROM_READ_STATUS Status
  );

#endif // VTX_ROM_READ_H_
