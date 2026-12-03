/** @file
  Debug-transport selection and the guest side of the memory log ring.

  The 16550 transport costs ~8.7 ms for a 100-character line at 115200 baud
  and is written byte-by-byte with a THRE|TEMT wait, with IF=0 in VMX root.
  That is both slow and a timing perturbation (it changes whether the guest
  bugchecks at all).  This header describes the alternative: a producer that
  formats the same bytes into a fixed guest-physical ring and never waits for
  a device, drained by a host-side Bochs instrumentation hook.

  The selection is a PCD so a real-hardware build can never silently log into
  a ring that nobody drains:

    PcdSse42HvDebugTransport = 0 (serial, default)  -> 16550, works anywhere
    PcdSse42HvDebugTransport = 1 (ring)             -> only for rig builds

  If ring mode is selected but the fixed block cannot be reserved (or the
  geometry is invalid) the driver falls back to the 16550 and says so, so a
  misconfigured rig build still produces a log.

  Ring layout (all little-endian; the host-side duplicate of this layout lives
  in edkenv/Bochs/bochs/iodev/keyboard.cc):

    offset 0x000  header page (1024 bytes reserved, 0x48 used)
    offset 0x1000 data area, DataSize bytes, DataSize is a power of two.
                  Total reservation = 0x1000 + DataSize.

  Announcing the ring to the host.  The guest reserves the block itself (fixed
  PCD hint first, a short list of likely-free addresses next, then any page),
  so it - not the runner - knows the physical address.  It publishes
  {base, size} once over Bochs-only I/O ports and the host hook starts
  draining there:

    0x4E0..0x4E7  base, LSB first
    0x4E8..0x4EB  size, LSB first
    0x4EC         commit, 0x52 ('R'); the host validates base/size on this write

  This is a one-time announcement, not a per-message channel: on real
  hardware the ports are simply unassigned (and ring mode is not selected
  there anyway).  It exists because a fixed physical address is not reliably
  free on every firmware: on the Clover rig 0x3FF00000 is outside the usable
  memory map, which is exactly how a "fixed address" design turns into a
  silent no-op.  PcdSse42HvDebugRingBase is therefore a PREFERENCE: 0 means
  "anywhere", and the host learns the real address from the announcement.

  Header:
    0x00 UINT32 Magic       0x53524C47 ("SRLG" in memory)
    0x04 UINT32 Version     1
    0x08 UINT32 HeaderSize  0x1000
    0x0C UINT32 DataSize    power of two
    0x10 UINT32 Flags       BIT0 = ready (set last, after all other fields)
    0x14 UINT32 MaxRecord   largest record (header+payload) the producer writes
    0x18 UINT64 Head        monotonic producer byte cursor (reservation order)
    0x20 UINT64 Tail        monotonic host consumer cursor (host-owned)
    0x28 UINT32 Dropped     messages dropped because the ring was full
    0x2C UINT32 DroppedBytes
    0x30 UINT32 Lock        producer lock (0 free, 1 held)
    0x34 UINT32 Sequence    committed message counter
    0x38 UINT64 Committed   committed message counter (wider copy)
    0x40 UINT32 LastDropLen payload size of the last dropped message
    0x44 UINT32 Generation  incremented on every Arm (guest re-arm/reboot);
                            the host uses it to restart its cursor without
                            mistaking the reset for a corrupt record

  Record at data + (cursor & (DataSize - 1)):
    0x00 UINT32 TotalLen   16-byte header + payload, rounded up to 4
    0x04 UINT32 PayloadLen 0xFFFFFFFF = wrap/pad marker, otherwise payload size
    0x08 UINT32 Sequence
    0x0C UINT32 Commit     0x544D4D43 ("CMMT") written last; 0x50415257 ("WRAP")
                           for a wrap/pad record.  A reader that does not see
                           the magic must not consume the record.
    payload bytes, zero padding to the 4-byte alignment

  Before a reservation is published (Head advanced), the producer CLEARS the
  record's Commit word.  Without that, a reader at the reservation offset can
  see a stale "CMMT" left by the previous lap around the ring - the bytes are
  new space but the old record was committed - and consume garbage, advancing
  its cursor past the producer.  Clearing the commit first makes the
  reservation visible as "uncommitted" from the instant its space is claimed.

  Overflow policy: the producer never spins on a full ring and never waits on
  the host.  If a message does not fit it is DROPPED and counted in Dropped /
  DroppedBytes; the host prints one "[bx ring: dropped N ...]" line the next
  time it drains, so a gap is always visible in the log and never silent.
  The ring therefore preserves the OLDEST messages of a run; because the host
  drains every 20 ms of emulated time, overflow means the guest produced more
  than DataSize bytes inside one tick, not that the log grew long.

  Copyright (c) 2024, Z.ai. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef SSE42HV_DEBUG_TRANSPORT_H_
#define SSE42HV_DEBUG_TRANSPORT_H_

#include <Uefi.h>

#define SSE42HV_DEBUG_TRANSPORT_SERIAL  0
#define SSE42HV_DEBUG_TRANSPORT_RING    1

#define SSE42HV_DEBUG_RING_MAGIC        0x53524C47u  // "SRLG"
#define SSE42HV_DEBUG_RING_VERSION      1u
#define SSE42HV_DEBUG_RING_HEADER_SIZE  0x1000u
#define SSE42HV_DEBUG_RING_RECORD_HDR   16u
#define SSE42HV_DEBUG_RING_COMMIT_MSG   0x544D4D43u  // "CMMT"
#define SSE42HV_DEBUG_RING_COMMIT_WRAP  0x50415257u  // "WRAP"
#define SSE42HV_DEBUG_RING_PAYLOAD_WRAP 0xFFFFFFFFu

#define SSE42HV_DEBUG_RING_FLAG_READY   0x00000001u

/**
  Publish a reserved block as the active log ring.  The caller has already
  reserved EFI_SIZE_TO_PAGES(Size) bytes at Base as EfiReservedMemoryType, so
  the OS will not reuse the memory after ExitBootServices.  Zeroes the block,
  writes the header and marks it ready; safe to call again on the same block
  after an S3 resume (the previous contents are re-initialised).

  @param[in] Base  Page-aligned physical address of the block.
  @param[in] Size  Total block size: 0x1000 header page + a power-of-two data
                   area of at least 4 KiB.

  @retval TRUE   The ring is armed and SerialPortWrite will use it.
  @retval FALSE  Invalid geometry; nothing changed (serial stays in use).
**/
BOOLEAN
EFIAPI
Sse42HvDebugRingArm (
  IN EFI_PHYSICAL_ADDRESS  Base,
  IN UINTN                 Size
  );

/**
  Stop using the ring.  Debug output returns to the 16550.  The block is not
  freed (it is EfiReservedMemoryType and may still be drained).
**/
VOID
EFIAPI
Sse42HvDebugRingDisarm (
  VOID
  );

/**
  Re-attach to a ring that is already initialised, WITHOUT zeroing it or
  resetting its cursors.  This is the S3 path: the driver entry point can run
  again after a resume while the reserved block still holds the pre-suspend
  log, and the host must see one continuous stream across the suspend.
  Validates the header before trusting any of it.

  @param[in] Base  Page-aligned physical address of the block.
  @param[in] Size  Total block size.

  @retval TRUE   The existing header is ours and the ring is now active.
  @retval FALSE  No valid ring there; nothing changed.
**/
BOOLEAN
EFIAPI
Sse42HvDebugRingAttach (
  IN EFI_PHYSICAL_ADDRESS  Base,
  IN UINTN                 Size
  );

/**
  TRUE when the ring is armed and writes are being accepted.
**/
BOOLEAN
EFIAPI
Sse42HvDebugRingActive (
  VOID
  );

/**
  Physical address and size of the armed ring (0 when not armed).  The driver
  entry point uses these to probe for a ring left behind by an earlier entry
  (S3 resume) before allocating a new block.
**/
EFI_PHYSICAL_ADDRESS
EFIAPI
Sse42HvDebugRingBase (
  VOID
  );

UINTN
EFIAPI
Sse42HvDebugRingSize (
  VOID
  );

/**
  Publish the armed ring's {base, size} to the host on the announce ports
  (0x4E0..0x4EC).  One-time, no per-message cost; a no-op unless the ring is
  armed.  On real hardware the writes land on unassigned ports and are
  ignored - ring mode is a rig-only configuration anyway.
**/
VOID
EFIAPI
Sse42HvDebugRingAnnounce (
  VOID
  );

/**
  Producer entry used by SerialPortWrite when the ring transport is selected.
  Never waits for the host; may spin briefly on the cross-CPU producer lock
  and on a full ring it drops the message and counts it.

  @param[in] Buffer  Bytes to append (one DEBUG() message).
  @param[in] Length  Number of bytes.

  @return Length (the caller treats the message as handled either way; a
          dropped message is counted in the header, not reported back).
**/
UINTN
EFIAPI
Sse42HvDebugRingWrite (
  IN CONST UINT8  *Buffer,
  IN UINTN         Length
  );

/**
  v42 (audit C): lap-crossing self-test for the ring producer.

  Drives a synthetic ring in a static buffer exactly to the point where the next
  record wraps, so it pins:
    * the real record is written at offset 0 (indexed through the data mask),
      not at mRingData + DataSize (one record past the allocation);
    * the WRAP marker at the tail offset is committed;
    * a canary region immediately after the data area is untouched.
  Before the fix the record write landed in the canary and offset 0 kept the
  previous lap's bytes.

  Must be called BEFORE the production ring is armed (it saves and restores the
  binding, but a live ring would be disturbed mid-boot).

  @retval TRUE   the lap-crossing record landed correctly.
  @retval FALSE  the ring indexed past its data area.
**/
BOOLEAN
EFIAPI
Sse42HvDebugRingSelfTest (
  VOID
  );

#endif
