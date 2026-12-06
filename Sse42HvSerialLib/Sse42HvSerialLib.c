/** @file
  Bounded, self-initialising 16550 serial port library for Sse42HvDxe.

  Why this exists: DEBUG() output is the only window into a hypervisor
  bring-up, so a debug print must never be able to hang the machine.  The
  stock BaseSerialPortLib16550 polls TEMT|THRE forever and trusts the
  firmware's line-control/divisor state; on a firmware that leaves the UART
  in a state its SerialPortInitialize() does not fully restore that turns a
  diagnostic into a deadlock that looks exactly like a hypervisor bug.

  This library
    * programs the UART unconditionally before first use: IER=0, 8N1,
      divisor from PcdSerialBaudRate/PcdSerialClockRate, FIFOs enabled and
      cleared, then reads LSR once to drop stale line-status state;
    * waits for THRE|TEMT with a bounded budget (TSC deadline plus a hard
      spin cap), never an unbounded while;
    * keeps the normal path cheap - one LSR poll per byte, and the
      THRE|TEMT wait preserves the byte-at-a-time pacing the driver's log
      readability depends on;
    * on timeout records the LSR snapshot and the timeout count, emits one
      diagnostic line (written directly, because DEBUG() here would recurse
      into SerialPortWrite) and, after N consecutive timeouts, permanently
      disables itself instead of ever blocking again.

  Bochs's port 0xE9 gets 'T' on the first timeout and 'X' when output is
  disabled, so a wedged UART is visible in the run's stdout even if the
  UART itself cannot carry the diagnostic.

  Transport selection (PcdSse42HvDebugTransport): the same SerialPortWrite
  entry point either drives the UART (default, works on real hardware) or
  appends the message to the guest-physical memory ring described in
  Sse42HvDebugTransport.h (rig builds only).  The ring is armed by the driver
  entry point after it reserves the fixed block; until then - and if the
  reservation fails - writes fall back to the UART, so a misconfigured rig
  build still produces a log instead of silently discarding it.

  Release switch (PcdSse42HvSerialLog): FALSE turns ALL of the above into a
  transport-level no-op before any port I/O (see SerialLogEnabled).  This is
  the hardware profile for a board with no serial ports; it does not change
  DEBUG() compilation, KAT decisions or POST codes - only where the bytes go
  (nowhere).

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/IoLib.h>
#include <Library/PcdLib.h>
#include <Library/SerialPortLib.h>

#include "Sse42HvDebugTransport.h"

//
// 16550 register offsets for a legacy COM port (stride 1, port I/O).
//
#define UART_THR  0
#define UART_IER  1
#define UART_FCR  2
#define UART_LCR  3
#define UART_MCR  4
#define UART_LSR  5

#define LSR_DR    0x01
#define LSR_THRE  0x20
#define LSR_TEMT  0x40

#define LCR_DLAB  0x80
#define LCR_8N1   0x03

#define FCR_ENABLE    0x01
#define FCR_CLEAR_RX  0x02
#define FCR_CLEAR_TX  0x04
#define FCR_64BYTE    0x20

//
// How long to wait for the transmitter before dropping a byte: 20,000,000
// TSC ticks is ~6.7 ms on a 3 GHz part and ~100 ms on this Bochs rig, i.e.
// tens to hundreds of character times at 115200 baud.  A timeout therefore
// means "this UART is not coming back", not "the character is slow".
//
#define TX_TSC_BUDGET        20000000ULL
#define TX_REPORT_TSC_BUDGET  2000000ULL
#define TX_SPIN_LIMIT          2000000u

//
// After this many *consecutive* timed-out bytes the port is declared dead:
// debug output stops for good, so a misbehaving UART costs a bounded number
// of busy-waits and never the machine.
//
#define TX_TIMEOUT_LIMIT  8u

//
// Bochs debug console markers: 'T' = first timeout, 'X' = port disabled.
//
#define MARK(Ch)  IoWrite8 (0xE9, (UINT8)(Ch))

STATIC UINT16   mBase        = 0;
STATIC BOOLEAN  mInitialised = FALSE;
STATIC BOOLEAN  mDisabled    = FALSE;
STATIC BOOLEAN  mReported    = FALSE;
STATIC UINT32   mTimeouts    = 0;
STATIC UINT32   mConsecutive = 0;
STATIC UINT8    mLastLsr     = 0;

/**
  TRUE when this build transports DEBUG output at all.

  FALSE is the hardware profile: a board with no serial ports.  Every public
  entry point below returns BEFORE it programs the UART, polls LSR or writes a
  byte, so the image contains no in/out to 0x2F8/0x3F8 from the log path, no
  THRE/TEMT wait and no timeout state machine.  The switch deliberately does
  NOT shorten DEBUG(): PcdDebugPropertyMask stays 0x6 (PRINT+CODE), so every
  DEBUG() call still compiles, still evaluates its arguments and still runs the
  same control flow - only the transport discards the bytes.  That is the
  property the v34 image (mask 0x4) lost, and it cost a round of wrong
  conclusions.

  The rig ring is gated by the same switch: a hardware image must never
  announce a ring on the Bochs-only ports.
**/
STATIC
BOOLEAN
SerialLogEnabled (
  VOID
  )
{
  return FeaturePcdGet (PcdSse42HvSerialLog);
}

STATIC
UINT8
ReadReg (
  IN UINT8  Offset
  )
{
  return IoRead8 ((UINT16)(mBase + Offset));
}

/**
  TRUE when DEBUG output must go to the memory ring: the image was built for
  ring mode AND the driver entry point successfully reserved the fixed block.
  Before the arming call, and after a failed reservation, this is FALSE and
  the UART carries the log - a build that cannot be drained must not swallow
  its own diagnostics.
**/
STATIC
BOOLEAN
UseRing (
  VOID
  )
{
  return (BOOLEAN)((PcdGet8 (PcdSse42HvDebugTransport) == SSE42HV_DEBUG_TRANSPORT_RING) &&
                   Sse42HvDebugRingActive ());
}

STATIC
VOID
WriteReg (
  IN UINT8  Offset,
  IN UINT8  Value
  )
{
  IoWrite8 ((UINT16)(mBase + Offset), Value);
}

/**
  Wait, within a bounded budget, until both the transmit hold register and
  the shift register are empty (the same condition the stock library waits
  on forever).  Returns TRUE when ready, FALSE on timeout, and always hands
  back the last LSR value it saw.

  @param[out] Lsr     Last LSR value read.
  @param[in]  Budget  TSC-tick budget; 0 uses the normal TX budget.
**/
STATIC
BOOLEAN
WaitTxReady (
  OUT UINT8   *Lsr,
  IN  UINT64  Budget
  )
{
  UINT64  Start;
  UINT32  Spin;
  UINT8   Value;

  if (Budget == 0) {
    Budget = TX_TSC_BUDGET;
  }

  Start = AsmReadTsc ();
  for (Spin = 0; Spin < TX_SPIN_LIMIT; Spin++) {
    Value = ReadReg (UART_LSR);
    if ((Value & (LSR_THRE | LSR_TEMT)) == (LSR_THRE | LSR_TEMT)) {
      *Lsr = Value;
      return TRUE;
    }

    //
    // Belt and braces: the TSC deadline is the real budget, the spin cap
    // keeps the loop bounded even on a CPU where the TSC does not advance
    // (a virtualised TSC, for example).
    //
    if ((AsmReadTsc () - Start) >= Budget) {
      *Lsr = Value;
      return FALSE;
    }

    CpuPause ();
  }

  *Lsr = ReadReg (UART_LSR);
  return FALSE;
}

/**
  Send one byte directly, with a bounded wait that does NOT touch the
  timeout counters and does NOT consult mDisabled.  Used only by the
  timeout report itself.

  @retval TRUE   Byte accepted by the transmitter.
  @retval FALSE  Transmitter never became ready; byte dropped.
**/
STATIC
BOOLEAN
SendByteRaw (
  IN UINT8  Value
  )
{
  UINT8  Lsr;

  if (!WaitTxReady (&Lsr, TX_REPORT_TSC_BUDGET)) {
    return FALSE;
  }

  WriteReg (UART_THR, Value);
  return TRUE;
}

/**
  Emit a NUL-terminated string through SendByteRaw, giving up as soon as a
  few bytes in a row time out so the report itself can never become the
  hang it is reporting.
**/
STATIC
VOID
SendStringRaw (
  IN CONST CHAR8  *Text
  )
{
  UINT32  Misses = 0;

  while (*Text != '\0') {
    if (SendByteRaw ((UINT8)*Text)) {
      if (Misses != 0) {
        Misses--;
      }
    } else {
      Misses++;
      if (Misses >= 4) {
        return;
      }
    }

    Text++;
  }
}

/**
  Emit the one diagnostic line for the first timeout.  The LSR snapshot is
  what tells the next run whether the port was stuck with THRE set (a timer
  problem), stuck at 0 (no UART answering) or something in between.

  @param[in] Lsr  LSR value captured when the wait timed out.
**/
STATIC
VOID
ReportTimeout (
  IN UINT8  Lsr
  )
{
  CHAR8        Buffer[96];
  UINTN        Index;
  CONST CHAR8  *Text;
  STATIC CONST CHAR8  Hex[] = "0123456789ABCDEF";

  Text = "\r\nserial: THRE timeout, LSR=0x";
  for (Index = 0; (Text[Index] != '\0') && (Index < sizeof (Buffer) - 1); Index++) {
    Buffer[Index] = Text[Index];
  }

  Buffer[Index++] = Hex[(Lsr >> 4) & 0xF];
  Buffer[Index++] = Hex[Lsr & 0xF];

  Text = " - debug output disabled after 8\r\n";
  while ((*Text != '\0') && (Index < sizeof (Buffer) - 1)) {
    Buffer[Index++] = *Text++;
  }

  Buffer[Index] = '\0';
  SendStringRaw (Buffer);
}

/**
  Program the UART (8N1, interrupts off, FIFOs enabled and cleared) and
  reset the timeout state.  Performed unconditionally on every call: the
  firmware's leftovers are never trusted.
**/
RETURN_STATUS
EFIAPI
SerialPortInitialize (
  VOID
  )
{
  UINT32  Baud;
  UINT32  Clock;
  UINT32  Divisor;
  UINT8   Fcr;

  //
  // Hardware profile: no transport.  Returning SUCCESS here keeps the library
  // constructor path identical (DebugLib treats an INIT failure as fatal);
  // nothing below runs, so the UART is never programmed.
  //
  if (!SerialLogEnabled ()) {
    mInitialised = FALSE;
    mDisabled    = FALSE;
    return RETURN_SUCCESS;
  }

  //
  // v56 (audit L-6): this library drives a PORT-I/O 16550 (stride 1, IoRead8 /
  // IoWrite8), so the register base is a 16-bit I/O port.  PcdSerialRegisterBase
  // is a 64-bit PCD (MMIO UARTs put their base there), and the old
  // (UINT16)PcdGet64() silently truncated anything above 64 KiB - programming a
  // totally different port.  Refuse instead: a wrong UART base is worse than
  // no debug output, and MARK('B') still makes the refusal visible.
  //
  {
    UINT64  Base64 = PcdGet64 (PcdSerialRegisterBase);

    if (Base64 == 0) {
      Base64 = 0x3F8;
    }
    if (Base64 > 0xFFFF) {
      mBase     = 0;
      mDisabled = TRUE;
      MARK ('B');
      return EFI_UNSUPPORTED;
    }
    mBase = (UINT16)Base64;
  }

  Baud  = (UINT32)PcdGet32 (PcdSerialBaudRate);
  Clock = (UINT32)PcdGet32 (PcdSerialClockRate);
  if (Baud == 0) {
    Baud = 115200;
  }

  if (Clock == 0) {
    Clock = 1843200;
  }

  Divisor = Clock / (16 * Baud);
  if (Divisor == 0) {
    Divisor = 1;
  }

  //
  // Interrupts off first: nothing in this driver takes the UART's IRQ, and
  // a firmware-left IER is the last thing we want firing mid-bring-up.
  //
  WriteReg (UART_IER, 0x00);

  //
  // Divisor latches, then 8N1 with DLAB cleared (8 data bits, no parity,
  // one stop bit).
  //
  WriteReg (UART_LCR, (UINT8)(LCR_DLAB | LCR_8N1));
  WriteReg (UART_THR, (UINT8)(Divisor & 0xFF));
  WriteReg (UART_IER, (UINT8)((Divisor >> 8) & 0xFF));
  WriteReg (UART_LCR, LCR_8N1);

  //
  // Enable and clear both FIFOs.  The writer below still waits for TEMT
  // before every byte, so this does not change pacing - it only ensures a
  // 16550-compatible transmit path instead of relying on a firmware state
  // we cannot verify.
  //
  Fcr = (UINT8)(FCR_ENABLE | FCR_CLEAR_RX | FCR_CLEAR_TX);
  Fcr |= (UINT8)(PcdGet8 (PcdSerialFifoControl) & FCR_64BYTE);
  WriteReg (UART_FCR, Fcr);

  //
  // Read LSR once: drops stale line-status bits (and mirrors the stock
  // library's "verify the transmitter is alive" read without waiting on
  // it).
  //
  (VOID)ReadReg (UART_LSR);

  //
  // DTR | RTS asserted so a real cable/level shifter sees the port as open.
  //
  WriteReg (UART_MCR, 0x03);

  mInitialised = TRUE;
  mDisabled    = FALSE;
  mReported    = FALSE;
  mTimeouts    = 0;
  mConsecutive = 0;
  mLastLsr     = 0;

  return RETURN_SUCCESS;
}

/**
  Write bytes, dropping any whose transmitter never becomes ready.

  The return value is the number of bytes the caller should consider
  handled; a timed-out byte is dropped, not retried (retrying the same
  condition is exactly the deadlock this library exists to prevent), and
  is therefore NOT counted - the return value used to be NumberOfBytes
  unconditionally, which told a caller that every byte had been sent even
  when the 8-strike disable (which only fires on *consecutive* timeouts)
  never triggered and the whole transfer had been dropped.
**/
UINTN
EFIAPI
SerialPortWrite (
  IN UINT8  *Buffer,
  IN UINTN  NumberOfBytes
  )
{
  UINTN  Index;
  UINTN  Written;
  UINT8  Lsr;

  //
  // Transport-level no-op: no ring, no UART programming, no LSR poll, no
  // timeout bookkeeping.  This is the first statement on purpose - a silent
  // image must not even touch the port to discover that it is absent.
  //
  if (!SerialLogEnabled ()) {
    return 0;
  }

  if ((Buffer == NULL) || (NumberOfBytes == 0)) {
    return 0;
  }

  if (UseRing ()) {
    return Sse42HvDebugRingWrite (Buffer, NumberOfBytes);
  }

  if (!mInitialised) {
    SerialPortInitialize ();
  }

  if (mDisabled) {
    return 0;
  }

  Written = 0;
  for (Index = 0; Index < NumberOfBytes; Index++) {
    if (!WaitTxReady (&Lsr, 0)) {
      //
      // Record the condition: the LSR snapshot is the measurement, the
      // counters are the evidence.
      //
      mLastLsr = Lsr;
      mTimeouts++;
      mConsecutive++;

      if (!mReported) {
        mReported = TRUE;
        MARK ('T');
        ReportTimeout (Lsr);
      }

      if (mConsecutive >= TX_TIMEOUT_LIMIT) {
        //
        // Permanently off: never block on this port again.
        //
        mDisabled = TRUE;
        MARK ('X');
        return Written;
      }

      //
      // Drop this byte and move on; the port may recover for the next one.
      //
      continue;
    }

    mConsecutive = 0;
    WriteReg (UART_THR, Buffer[Index]);
    Written++;
  }

  return Written;
}

/**
  Read whatever bytes are already present (never blocks).
**/
UINTN
EFIAPI
SerialPortRead (
  IN  UINT8  *Buffer,
  IN  UINTN  NumberOfBytes
  )
{
  UINTN  Index = 0;

  if (!SerialLogEnabled ()) {
    return 0;
  }

  if ((Buffer == NULL) || (NumberOfBytes == 0) || !mInitialised) {
    return 0;
  }

  if (UseRing ()) {
    return 0;
  }

  while ((Index < NumberOfBytes) && ((ReadReg (UART_LSR) & LSR_DR) != 0)) {
    Buffer[Index++] = ReadReg (UART_THR);
  }

  return Index;
}

/**
  TRUE when a byte is waiting.
**/
BOOLEAN
EFIAPI
SerialPortPoll (
  VOID
  )
{
  if (!SerialLogEnabled ()) {
    return FALSE;
  }

  if (!mInitialised || UseRing ()) {
    return FALSE;
  }

  return (BOOLEAN)((ReadReg (UART_LSR) & LSR_DR) != 0);
}

/**
  Modem control is not used by this driver.
**/
RETURN_STATUS
EFIAPI
SerialPortSetControl (
  IN UINT32  Control
  )
{
  return RETURN_UNSUPPORTED;
}

RETURN_STATUS
EFIAPI
SerialPortGetControl (
  OUT UINT32  *Control
  )
{
  if (Control == NULL) {
    return RETURN_INVALID_PARAMETER;
  }

  *Control = 0;
  return RETURN_SUCCESS;
}

/**
  Line settings are fixed: reprogramming them mid-run is what got us here.
**/
RETURN_STATUS
EFIAPI
SerialPortSetAttributes (
  IN OUT UINT64         *BaudRate,
  IN OUT UINT32         *ReceiveFifoDepth,
  IN OUT UINT32         *Timeout,
  IN OUT EFI_PARITY_TYPE *Parity,
  IN OUT UINT8          *DataBits,
  IN OUT EFI_STOP_BITS_TYPE *StopBits
  )
{
  return RETURN_UNSUPPORTED;
}
