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
  IoRead8
};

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
  Puts (" vendor=");
  PutHex16 (Result.PciVendorId);
  Puts (" device=");
  PutHex16 (Result.PciDeviceId);
  Puts ("\r\n");

  if ((Ok != 0) && (Result.Rung == 1)) {
    Puts ("VTX-PROBE: PASS rung1\r\n");
  } else {
    Puts ("VTX-PROBE: FAIL\r\n");
  }
  Puts ("VTX-PROBE: end\r\n");

  for (;;) {
    __asm__ volatile ("cli; hlt");
  }
}
