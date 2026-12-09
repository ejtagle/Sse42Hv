/* SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0 */
/* Copyright (c) 2026 Eduardo Jose Tagle <ejtagle@hotmail.com> */
/*
 * CI-only platform adapter for the "unmodified VtxReadRom against the
 * emulated ICH7 SPI controller" arm (hw/bochs/README.md, patch 0009).
 *
 * This file is NOT part of the reader: it compiles hw/bios/vtx_rom_read.c
 * unchanged (with VTX_ROM_READ_ENABLE) and supplies the VTX_ROM_READ_IO the
 * module expects.  PCI config goes through the 0xCF8/0xCFC pair, the MMIO
 * accessors are plain volatile loads/stores, and the serial console is the
 * 16550 at 0x3F8.  The image is left at PROBE_BUFFER for the host's
 * BX_MEMDUMP; this code never writes flash.
 *
 * Built and linked by hw/bochs/spi_probe.py:
 *   clang --target=i386-elf -m32 -ffreestanding -nostdlib ... -c
 *   ld.lld -m elf_i386 -Ttext 0x10000 -e _start ...
 *   llvm-objcopy -O binary
 */

#include "vtx_types.h"
#include "vtx_rom_read.h"

#define COM1_BASE       0x3F8u
#define PCI_CONFIG_ADDR 0xCF8u
#define PCI_CONFIG_DATA 0xCFCu

/* The dump buffer the host reads with BX_MEMDUMP; 8 MiB is the largest
 * candidate size the reader can accept, and the guest is booted with more
 * RAM than that. */
#define PROBE_BUFFER      ((UINT8 *)0x00200000u)
#define PROBE_BUFFER_SIZE (8u * 1024u * 1024u)

static inline void OutB(UINT16 Port, UINT8 Value)
{
  __asm__ volatile ("outb %0, %1" : : "a" (Value), "Nd" (Port));
}

static inline UINT8 InB(UINT16 Port)
{
  UINT8 Value;
  __asm__ volatile ("inb %1, %0" : "=a" (Value) : "Nd" (Port));
  return Value;
}

static inline void OutL(UINT16 Port, UINT32 Value)
{
  __asm__ volatile ("outl %0, %1" : : "a" (Value), "Nd" (Port));
}

static inline UINT32 InL(UINT16 Port)
{
  UINT32 Value;
  __asm__ volatile ("inl %1, %0" : "=a" (Value) : "Nd" (Port));
  return Value;
}

static void SerialInit (VOID)
{
  OutB (COM1_BASE + 1, 0x00);
  OutB (COM1_BASE + 3, 0x80);
  OutB (COM1_BASE + 0, 0x01);   /* divisor 1: 115200 */
  OutB (COM1_BASE + 1, 0x00);
  OutB (COM1_BASE + 3, 0x03);   /* 8N1 */
  OutB (COM1_BASE + 2, 0xC7);
  OutB (COM1_BASE + 4, 0x03);
}

static void PutC (CHAR8 C)
{
  while ((InB (COM1_BASE + 5) & 0x20u) == 0) {
  }
  OutB (COM1_BASE, (UINT8)C);
}

static void Puts (CONST CHAR8 *Text)
{
  while (*Text != 0) {
    PutC (*Text++);
  }
}

static void PutHex32 (UINT32 Value)
{
  INT32  Shift;
  for (Shift = 28; Shift >= 0; Shift -= 4) {
    UINT8 Digit = (UINT8)((Value >> Shift) & 0xFu);
    PutC ((CHAR8)((Digit < 10) ? ('0' + Digit) : ('a' + Digit - 10)));
  }
}

static void PutHex16 (UINT16 Value)
{
  INT32 Shift;
  for (Shift = 12; Shift >= 0; Shift -= 4) {
    UINT8 Digit = (UINT8)((Value >> Shift) & 0xFu);
    PutC ((CHAR8)((Digit < 10) ? ('0' + Digit) : ('a' + Digit - 10)));
  }
}

/* ---- the injected platform: PCI config, MMIO, I/O ports ----------------- */

static UINT32
PciRead32 (
  UINT8 Bus,
  UINT8 Device,
  UINT8 Function,
  UINT8 Register
  )
{
  UINT32 Address;

  Address = 0x80000000u |
            ((UINT32)Bus << 16) |
            ((UINT32)Device << 11) |
            ((UINT32)Function << 8) |
            (Register & 0xFCu);
  OutL ((UINT16)PCI_CONFIG_ADDR, Address);
  return InL ((UINT16)PCI_CONFIG_DATA);
}

static UINT8
PciRead8 (
  UINT8 Bus,
  UINT8 Device,
  UINT8 Function,
  UINT8 Register
  )
{
  return (UINT8)(PciRead32 (Bus, Device, Function, Register) >>
                 ((Register & 3u) * 8u));
}

static UINT16 MemRead16 (UINT32 Address)
{
  return *(volatile UINT16 *)(UINT32)Address;
}

static UINT32 MemRead32 (UINT32 Address)
{
  return *(volatile UINT32 *)(UINT32)Address;
}

static UINT8 MemRead8 (UINT32 Address)
{
  return *(volatile UINT8 *)(UINT32)Address;
}

static VOID MemWrite8 (UINT32 Address, UINT8 Value)
{
  *(volatile UINT8 *)(UINT32)Address = Value;
}

static VOID MemWrite16 (UINT32 Address, UINT16 Value)
{
  *(volatile UINT16 *)(UINT32)Address = Value;
}

static VOID MemWrite32 (UINT32 Address, UINT32 Value)
{
  *(volatile UINT32 *)(UINT32)Address = Value;
}

static VOID IoWrite8 (UINT16 Port, UINT8 Value)
{
  OutB (Port, Value);
}

static UINT8 IoRead8 (UINT16 Port)
{
  return InB (Port);
}

static VTX_ROM_READ_IO mIo = {
  PciRead8,
  PciRead32,
  MemRead16,
  MemRead32,
  MemWrite16,
  MemWrite32,
  IoWrite8,
  IoRead8,
  MemRead8,
  MemWrite8
};

/* ---- the read-only rejection probe -------------------------------------- */
/*
 * Before the reader runs, issue one program opcode directly and prove the
 * emulated controller refused it.  The reader itself must never emit one, so
 * this is the only place the refusal path is exercised; the dump hash then
 * proves the backing flash was not modified.  Each controller signals the
 * refusal differently, which is the point of the per-backend code below.
 */
static void
RejectProbe (
  VOID
  )
{
#if defined (PROBE_BACKEND_AMD)
  UINT8   Ptr;
  UINT32  Bar = 0xFEC10000u;

  MemWrite8 (Bar + 0x00, 0x02);            /* PAGE PROGRAM, must be refused */
  MemWrite8 (Bar + 0x01, (1u << 4) | 3u);  /* rx=1, tx=3 */
  MemWrite8 (Bar + 0x02, (UINT8)(MemRead8 (Bar + 0x02) | 0x10u));
  MemWrite8 (Bar + 0x0C, 0x00);            /* address 0x000010 */
  MemWrite8 (Bar + 0x0C, 0x00);
  MemWrite8 (Bar + 0x0C, 0x10);
  MemWrite8 (Bar + 0x02, (UINT8)(MemRead8 (Bar + 0x02) | 0x01u));
  Ptr = (UINT8)(MemRead8 (Bar + 0x0D) & 0x07u);
  Puts ("VTX-PROBE: reject=amd ptr=");
  PutHex32 (Ptr);
  Puts ("\r\n");
#elif defined (PROBE_BACKEND_NV)
  UINT8   State;
  UINT8   Value;
  UINT32  Bar = 0xFEBF0000u;
  UINT32  Bit;

  State = MemRead8 (Bar + 0x530u);
  MemWrite8 (Bar + 0x530u, (UINT8)(State | 0x01u));   /* request */
  while ((MemRead16 (Bar + 0x530u) & 0x0100u) == 0) {
  }
  State = (UINT8)(MemRead8 (Bar + 0x530u) & (UINT8)~0x02u);  /* CS# low */
  MemWrite8 (Bar + 0x530u, State);
  /* 0x02 (PAGE PROGRAM), then address 0x000010: four bytes, MSB first. */
  for (Bit = 0; Bit < 32; Bit++) {
    UINT8  Byte = (Bit < 8) ? 0x02u : ((Bit < 16) ? 0x00u :
                  ((Bit < 24) ? 0x00u : 0x10u));
    UINT8  MosI = (UINT8)((Byte >> (7 - (Bit & 7u))) & 1u);

    State = (UINT8)((State & (UINT8)~0x0Cu) | (MosI ? 0x08u : 0u));
    MemWrite8 (Bar + 0x530u, State);
    State = (UINT8)(State | 0x04u);
    MemWrite8 (Bar + 0x530u, State);
  }
  Value = 0;
  for (Bit = 0; Bit < 8; Bit++) {
    State = (UINT8)(State & (UINT8)~0x04u);
    MemWrite8 (Bar + 0x530u, State);
    State = (UINT8)(State | 0x04u);
    MemWrite8 (Bar + 0x530u, State);
    Value = (UINT8)((Value << 1) |
                    ((MemRead8 (Bar + 0x530u) >> 4) & 1u));
  }
  State = (UINT8)((State & (UINT8)~0x04u) | 0x02u);   /* CS# high */
  MemWrite8 (Bar + 0x530u, State);
  State = (UINT8)(MemRead8 (Bar + 0x530u) & (UINT8)~0x01u);
  MemWrite8 (Bar + 0x530u, State);                     /* release */
  Puts ("VTX-PROBE: reject=nv data=");
  PutHex32 (Value);
  Puts ("\r\n");
#else
  UINT16  Status;
  UINT32  SpiBar = 0xFED1F020u;

  /* Reset OPMENU slot 1 is 0x02 (PAGE PROGRAM) in patch 0009's table. */
  MemWrite16 (SpiBar + 0x00u,
              (UINT16)((MemRead16 (SpiBar + 0x00u) & 0x7FF0u) | 0x000Cu));
  MemWrite32 (SpiBar + 0x04u, 0x00000010u);
  MemWrite16 (SpiBar + 0x02u, (UINT16)(0x4000u | (1u << 4) | 0x0002u));
  Status = MemRead16 (SpiBar + 0x00u);
  MemWrite16 (SpiBar + 0x00u,
              (UINT16)((Status & 0x7FF0u) | 0x0008u));
  Puts ("VTX-PROBE: reject=ich7 spis=");
  PutHex16 (Status);
  Puts ("\r\n");
#endif
}


/* ---- the arm ------------------------------------------------------------ */

void
vtx_probe_main (
  VOID
  )
{
  VTX_ROM_READ_RESULT Result;
  BOOLEAN             Ok;

  SerialInit ();
  Puts ("VTX-PROBE: begin\r\n");
  RejectProbe ();

  Puts ("VTX-PROBE: pci=");
  PutHex32 (PciRead32 (0, 0x1F, 0, 0xF0));
  Puts (" alias=");
  PutHex32 (MemRead32 (0xFFFFFFE0u));
  Puts (" spis=");
  PutHex16 (MemRead16 (0xFED1F020u));
  Puts ("\r\n");
  Ok = VtxReadRom (&mIo, PROBE_BUFFER, PROBE_BUFFER_SIZE, &Result);

  Puts ("VTX-PROBE: status=");
  Puts (VtxRomReadStatusName (Result.Status));
  Puts (" rung=");
  PutHex32 (Result.Rung);
  Puts (" size=");
  PutHex32 (Result.RomSize);
  Puts (" cycles=");
  PutHex32 (Result.SpiCycles);
  Puts (" rcba=");
  PutHex32 (Result.Rcba);
  Puts (" spibar=");
  PutHex32 (Result.SpiBar);
  Puts (" bar=");
  PutHex32 (Result.PciBar);
  Puts (" tried=");
  PutHex32 (Result.SizesTried);
  Puts (" vendor=");
  PutHex16 (Result.PciVendorId);
  Puts (" device=");
  PutHex16 (Result.PciDeviceId);
  Puts ("\r\n");

  if (Ok != 0) {
    Puts ("VTX-PROBE: PASS\r\n");
  } else {
    Puts ("VTX-PROBE: FAIL\r\n");
  }
  Puts ("VTX-PROBE: end\r\n");

  for (;;) {
    __asm__ volatile ("cli; hlt");
  }
}
