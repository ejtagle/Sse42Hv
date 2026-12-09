/** @file
  VtxReadRom(): read the platform's flash image into a caller buffer.

  THIS IS THE ONE PART OF THE FEATURE THAT TOUCHES SILICON.

  It touches hardware: the flash alias in the last bytes of the 4 GiB address
  space, or a southbridge SPI controller.  Bochs models the alias and, through
  harness patches 0009 (ICH7) and 0010 (AMD SB and nVidia MCP), all three SPI
  controllers; the unmodified reader reads a synthetic 1 MiB flash
  byte-identically through each in emulation (docs/SPI_ROM_BACKENDS.md
  section 5).  A model is not a board, so the first execution on real silicon
  is still the experiment.  Off-board, CI also proves that this module
  compiles warning-clean behind its build flag with no firmware headers (the
  platform is injected through VTX_ROM_READ_IO, so the module has no external
  dependency) and that the ladder, the register sequences and every refusal
  behave against a synthetic register file per backend.

  THE LADDER (docs/ROM_SELF_ANALYSIS.md section 2.1)
  --------------------------------------------------
    rung 0   memory alias at 4 GiB - size, plain loads, no register writes.
             Probe 1/2/4/8 MiB by checking the marker that must sit at
             size-0x16 (AMIBIOSC) or the Award end marker at size-16/size-11.
    rung 1   Intel ICH7 legacy SPI at RCBA + 0x3020: SPIS/SPIC/SPIA/SPID,
             opcode 0x03 (READ) selected from the OPMENU slot that holds it,
             at most 64 bytes per cycle.
    rung 2   AMD SB600/SB700/710/750/SB800/810/850 SPI: the SPI ROM controller
             at PCI 0:0x14.3, BAR in config dword 0xA0, the legacy 8-byte FIFO
             at BAR+0x0C, opcode register at BAR+0x00, execute at BAR+0x02.
    rung 3   nVidia MCP55/61/65/67/68/78/MCP79/MCP89: a GPIO bit-bang on the
             SMBus device's 64 KiB BAR at +0x530, found by PCI class, not by a
             register FIFO.  See docs/SPI_ROM_BACKENDS.md section 1.3.
    never    the SMI path AFUDOS uses (docs/ROM_SELF_ANALYSIS.md section 1.5):
             it asks the firmware to do the read, so it is not an independent
             read, and this code never issues an SMI.

  WHICH BACKEND RUNS IS DECIDED BY PCI IDs, NOT BY TRYING ALL OF THEM
  -------------------------------------------------------------------
  Rung 0 runs first because it writes nothing.  If it cannot validate, this
  module reads the LPC bridge IDs and picks exactly one SPI backend:
  0:1F.0 for ICH7 (flashrom chipset_enable.c, enable_flash_ich7 entries),
  0:14.3 for AMD SB (flashrom sb600spi.c:sb600_probe_spi), and a bus-0 scan for
  an nVidia ISA bridge (flashrom chipset_enable.c, enable_flash_mcp6x_7x
  entries).  An unrecognised ID refuses with the ID in VTX_ROM_READ_RESULT
  .Detail; it never touches an SPI register on a guess.

  READ-ONLY, IN THE STRICT SENSE
  ------------------------------
  Rung 0 issues loads only.  The SPI rungs write exactly the controller cycle
  registers a read needs, and they write them by name:
    ICH7: SPIA (address), SPIC (cycle command), SPIS (write-1-to-clear the
          status bits our own read cycle set).
    AMD:  BAR+0x00 (opcode byte, only 0x03), BAR+0x01 (byte counts), BAR+0x02
          (Execute, FifoPtrClr), BAR+0x0C (the address bytes into the FIFO).
    nV:   the GPIO byte at SMBus BAR+0x530 (CS/SCK/MOSI and the request bit).
  They never write BIOS_CNTL (0:1F.0 0xDC, BIOSWE/BLE), never write an AMD
  SPI_CNTRL0 32-bit value (bits 22/23 SpiAccessMacRomEn/SpiHostAccessRomEn are
  clear-once), never write a restricted-command register, never write a
  protection register, and never emit a program/erase/write-status opcode
  (0x02, 0x06, 0xD8, 0x20, 0xC7, 0x01, 0x05).  A failure is a timeout or a
  refusal, not a modified flash.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef VTX_ROM_READ_H_
#define VTX_ROM_READ_H_

#include "vtx_types.h"

/**
  The rung numbers.  They are part of the result and of the log, and the
  refusal strings name them, so they are fixed here rather than being implicit
  in the ladder order.
**/
#define VTX_ROM_READ_RUNG_ALIAS  0u
#define VTX_ROM_READ_RUNG_ICH7   1u
#define VTX_ROM_READ_RUNG_AMD    2u
#define VTX_ROM_READ_RUNG_NV     3u
#define VTX_ROM_READ_RUNG_NONE   0xFFFFFFFFu

/**
  Which candidate flash sizes a rung probed.  Bit 0 is 512 KiB ... bit 4 is
  8 MiB.  Rung 0 and rung 1 keep their original 1/2/4/8 MiB ladder; the AMD and
  nVidia rungs use 512 KiB/1/2/4 MiB because the K8/K10 boards this targets
  shipped 512 KiB parts too.  The winning size is Result->ProbeSize.
**/
#define VTX_ROM_READ_SIZE_512K   (1u << 0)
#define VTX_ROM_READ_SIZE_1M     (1u << 1)
#define VTX_ROM_READ_SIZE_2M     (1u << 2)
#define VTX_ROM_READ_SIZE_4M     (1u << 3)
#define VTX_ROM_READ_SIZE_8M     (1u << 4)

typedef enum {
  VTX_ROM_READ_OK = 0,
  VTX_ROM_READ_REFUSED_BUFFER,        ///< the caller's buffer is too small
  VTX_ROM_READ_REFUSED_RUNG0,         ///< no candidate alias size validated
  VTX_ROM_READ_REFUSED_NO_CHIPSET,    ///< no recognised SPI controller; Detail has the IDs
  VTX_ROM_READ_REFUSED_BAR,           ///< the controller's BAR register is not usable
  VTX_ROM_READ_REFUSED_SPI_DISABLED,  ///< controller present but access is disabled
  VTX_ROM_READ_REFUSED_AMD_NO_SMBUS,  ///< AMD LPC found but its SMBus companion is not
  VTX_ROM_READ_REFUSED_UNSUPPORTED,   ///< a generation whose interface is not implemented
  VTX_ROM_READ_REFUSED_SPI_TIMEOUT,   ///< a controller cycle never completed
  VTX_ROM_READ_REFUSED_SPI_ERROR,     ///< a controller cycle completed with bad state
  VTX_ROM_READ_REFUSED_NV_NO_SMBUS,   ///< nVidia ISA bridge found but no MCP SMBus device
  VTX_ROM_READ_REFUSED_NV_LPC_BOOT,   ///< nVidia strap says the flash is on LPC, not SPI
  VTX_ROM_READ_REFUSED_NV_NO_GRANT,   ///< the MCP SPI bus grant never arrived
  VTX_ROM_READ_REFUSED_RUNG1,         ///< ICH7 SPI read produced no valid image
  VTX_ROM_READ_REFUSED_RUNG2,         ///< AMD SPI read produced no valid image
  VTX_ROM_READ_REFUSED_RUNG3,         ///< nVidia bit-bang produced no valid image
  VTX_ROM_READ_STATUS_MAX
} VTX_ROM_READ_STATUS;

/**
  The platform, injected so this module has no firmware headers and no libc.
  The firmware adapter implements these over PciRootBridgeIo / IoLib; the host
  compile check only needs them to exist as a type.

  Widths are explicit because each controller has its own register width.  The
  byte accessors exist for the AMD FIFO/pointer/execute bytes and for the
  nVidia GPIO byte; using a wider access there would touch neighbouring
  registers.  PciRead32 is used for IDs and the BAR dwords, PciRead8 for the
  AMD strap/mux bytes and the nVidia ISA strap byte.

  None of these are ever used to write flash contents.  MemWrite8/16/32 are
  used only on the controller's own cycle registers, listed in the file
  comment above, which is what makes a read cycle possible at all.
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
  UINT8   (*MemRead8)   (UINT32 Address);
  VOID    (*MemWrite8)  (UINT32 Address, UINT8 Value);
} VTX_ROM_READ_IO;

#define VTX_ROM_READ_DETAIL_MAX  96u

/**
  What happened, and on which rung.

  Rung is 0 for the memory alias, 1 for ICH7, 2 for AMD SB and 3 for nVidia,
  and VTX_ROM_READ_RUNG_NONE when no backend was selected.  Reason is a static
  string and is never NULL; Detail is a short ASCII explanation that carries
  the PCI ID of an unrecognised chipset, the chosen BAR, or the sizes that
  were probed.  Both are for the log; the caller's decision is Status.
**/
typedef struct {
  VTX_ROM_READ_STATUS  Status;
  UINT32               Rung;
  UINT32               RomSize;      ///< bytes placed in the buffer
  UINT32               FlashBase;    ///< flat base address the image was read from (rung 0)
  UINT16               PciVendorId;  ///< vendor of the LPC/ISA bridge that selected the backend
  UINT16               PciDeviceId;  ///< device of that bridge
  UINT8                ChipsetBus;   ///< and where it lives
  UINT8                ChipsetDevice;
  UINT8                ChipsetFunction;
  UINT16               BarVendorId;  ///< vendor of the device whose BAR was used (nVidia SMBus)
  UINT16               BarDeviceId;  ///< device of that device
  UINT8                BarBus;       ///< and where it lives
  UINT8                BarDevice;
  UINT8                BarFunction;
  UINT32               PciBar;       ///< the BAR after masking (AMD/nVidia); RCBA on ICH7
  UINT32               Rcba;         ///< RCBA as read, masked (rung 1 only)
  UINT32               SpiBar;       ///< RCBA + 0x3020 (rung 1 only)
  UINT32               SpiCycles;    ///< read cycles issued
  UINT32               ProbeSize;    ///< the candidate size that validated
  UINT32               SizesTried;   ///< VTX_ROM_READ_SIZE_* bit mask
  CONST CHAR8          *Reason;      ///< static status name, never NULL
  CHAR8                Detail[VTX_ROM_READ_DETAIL_MAX];
} VTX_ROM_READ_RESULT;

/**
  Read the flash image into Buffer.

  Tries rung 0, then selects exactly one SPI backend from the PCI IDs and
  tries that rung.  Every failure fills Result with a named status, the rung it
  failed on, and a Detail string.  On success Result->RomSize is the image size
  and the caller should run VtxRomAnalyse over Buffer, which is the full
  structural gate (docs/ROM_SELF_ANALYSIS.md section 2.4) - this function only
  checks the marker that makes a candidate size plausible, exactly as rungs 0
  and 1 always did.

  This function must be built with VTX_ROM_READ_ENABLE defined: the module is
  deliberately not part of any default build path until a platform adapter is
  wired and the first on-hardware run has been done.

  @retval TRUE   Result->Status == VTX_ROM_READ_OK.
  @retval FALSE  Result->Reason names the failing rung; Result->Detail says why.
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
