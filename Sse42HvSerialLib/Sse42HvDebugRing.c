/** @file
  Guest side of the memory debug-log ring (see Sse42HvDebugTransport.h for the
  layout and the overflow policy).

  This file deliberately contains no DEBUG()/ASSERT() - it sits underneath the
  debug library, and a diagnostic emitted from here would recurse back into
  SerialPortWrite and corrupt the record it is trying to report.

  Concurrency: the ring is a single-producer-at-a-time structure with a
  bounded spin lock.  DEBUG() can be reached from the BSP and from APs
  (VM-exit paths on every CPU), and two CPUs writing interleaved records would
  tear messages.  The lock hold time is one small memcpy (sub-microsecond),
  and the wait is bounded: after RING_LOCK_SPIN attempts the message is
  dropped and counted instead of spinning forever, so a CPU that died while
  holding the lock cannot wedge every other CPU's debug output.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/IoLib.h>
#include <Library/SynchronizationLib.h>

#include "Sse42HvDebugTransport.h"

//
// One-time host announcement ports (Bochs BX_LOG_RING hook, see keyboard.cc).
// 0x4FA..0x4FD are already used for the S3 wake vector and 0x4F0..0x4F9 for
// the loader, so this range is free.
//
#define RING_ANNOUNCE_BASE_PORT  0x4E0u
#define RING_ANNOUNCE_SIZE_PORT  0x4E8u
#define RING_ANNOUNCE_ACK_PORT   0x4ECu
#define RING_ANNOUNCE_ACK        0x52u   // 'R'

#pragma pack(1)
typedef struct {
  UINT32  Magic;
  UINT32  Version;
  UINT32  HeaderSize;
  UINT32  DataSize;
  UINT32  Flags;
  UINT32  MaxRecord;
  UINT64  Head;          // producer cursor, byte count (monotonic)
  UINT64  Tail;          // host consumer cursor, byte count (host-owned)
  UINT32  Dropped;       // messages dropped
  UINT32  DroppedBytes;
  UINT32  Lock;          // 0 free, 1 held
  UINT32  Sequence;
  UINT64  Committed;
  UINT32  LastDropLen;
  UINT32  Generation;
} SSE42HV_DEBUG_RING;

typedef struct {
  UINT32  TotalLen;
  UINT32  PayloadLen;
  UINT32  Sequence;
  UINT32  Commit;
} SSE42HV_DEBUG_RECORD;
#pragma pack()

//
// Bounded spin on the producer lock.  At tens of ns per memcpy a legitimately
// held lock is released in a handful of iterations; the cap exists so a CPU
// halted inside SerialPortWrite can only cost this many CpuPause()s.
//
#define RING_LOCK_SPIN  200000u

STATIC volatile SSE42HV_DEBUG_RING  *mRing = NULL;
STATIC UINT8                        *mRingData = NULL;
STATIC UINT32                        mRingDataMask = 0;
STATIC volatile BOOLEAN               mRingReady = FALSE;
STATIC EFI_PHYSICAL_ADDRESS          mRingBase = 0;
STATIC UINTN                         mRingSize = 0;

STATIC
BOOLEAN
AcquireLock (
  IN volatile UINT32  *Lock
  )
{
  UINT32  Spin;

  for (Spin = 0; Spin < RING_LOCK_SPIN; Spin++) {
    if (InterlockedCompareExchange32 (Lock, 0, 1) == 0) {
      return TRUE;
    }

    CpuPause ();
  }

  return FALSE;
}

STATIC
VOID
ReleaseLock (
  IN volatile UINT32  *Lock
  )
{
  MemoryFence ();
  *Lock = 0;
}

//
// Record header size: every record, including the WRAP marker, starts with a
// full SSE42HV_DEBUG_RECORD.  The wrap path must therefore never reserve less
// than this much padding (audit F-20).
//
STATIC_ASSERT (sizeof (SSE42HV_DEBUG_RECORD) == 16,
               "the wrap padding rule below assumes a 16-byte record header");

STATIC
VOID
CountDrop (
  IN UINTN  Length
  )
{
  volatile SSE42HV_DEBUG_RING  *Ring;

  Ring = mRing;
  if (Ring == NULL) {
    return;
  }

  InterlockedIncrement (&Ring->Dropped);
  //
  // v53 (audit F-24): DroppedBytes is a BYTE counter, not a second message
  // counter.  The old InterlockedIncrement added one per dropped message, so
  // the ring-loss statistic under-reported large records by orders of
  // magnitude.  Add the payload length with a CAS loop (this runs off the
  // producer lock, so a plain += would lose bytes when two CPUs drop at once).
  //
  {
    UINT32  Old;
    UINT32  New;

    do {
      Old = Ring->DroppedBytes;
      New = Old + (UINT32)Length;
    } while (InterlockedCompareExchange32 (
               (volatile UINT32 *)&Ring->DroppedBytes, Old, New) != Old);
  }
  Ring->LastDropLen = (UINT32)Length;
}

STATIC
BOOLEAN
RingGeometry (
  IN  EFI_PHYSICAL_ADDRESS  Base,
  IN  UINTN                 Size,
  OUT UINTN                 *DataSize
  )
{
  UINTN  Data;

  if ((Base == 0) || ((Base & (SIZE_4KB - 1)) != 0)) {
    return FALSE;
  }

  if (Size < SSE42HV_DEBUG_RING_HEADER_SIZE + SIZE_4KB) {
    return FALSE;
  }

  Data = Size - SSE42HV_DEBUG_RING_HEADER_SIZE;
  //
  // v48 (audit L-12): the mask and the record offsets are UINT32.  A ring
  // whose data area is >= 4 GiB would silently truncate
  // (UINT32)(DataSize - 1) and wrap Offset + Need, so cap it well below that.
  // 1 GiB is far larger than any transport this driver uses (the rig ring is
  // 64 KiB - 16 MiB) and keeps every UINT32 offset arithmetic exact.
  //
  if (Data > 0x40000000ULL) {
    return FALSE;
  }
  if ((Data & (Data - 1)) != 0) {
    //
    // The producer indexes with a mask; reject anything else rather than
    // silently corrupt the ring with a modulus that does not match.
    //
    return FALSE;
  }

  *DataSize = Data;
  return TRUE;
}

STATIC
VOID
RingBind (
  IN volatile SSE42HV_DEBUG_RING  *Ring,
  IN UINTN                         DataSize
  )
{
  mRingData     = (UINT8 *)(UINTN)Ring + SSE42HV_DEBUG_RING_HEADER_SIZE;
  mRingDataMask = (UINT32)(DataSize - 1);
  mRing         = Ring;
  mRingBase     = (EFI_PHYSICAL_ADDRESS)(UINTN)Ring;
  mRingSize     = DataSize + SSE42HV_DEBUG_RING_HEADER_SIZE;
  mRingReady    = TRUE;
}

BOOLEAN
EFIAPI
Sse42HvDebugRingArm (
  IN EFI_PHYSICAL_ADDRESS  Base,
  IN UINTN                 Size
  )
{
  volatile SSE42HV_DEBUG_RING  *Ring;
  UINTN                         DataSize;
  UINT32                        Generation;

  Sse42HvDebugRingDisarm ();

  if (!RingGeometry (Base, Size, &DataSize)) {
    return FALSE;
  }

  Ring = (volatile SSE42HV_DEBUG_RING *)(UINTN)Base;

  //
  // Preserve the generation counter across a re-arm: RAM survives a warm
  // reset, so after a guest reboot the header still holds the previous value.
  // The host uses the jump to restart its consumer cursor instead of
  // misreading a freshly-zeroed ring as a corrupt record.
  //
  Generation = 0;
  if ((Ring->Magic == SSE42HV_DEBUG_RING_MAGIC) &&
      (Ring->Version == SSE42HV_DEBUG_RING_VERSION))
  {
    Generation = Ring->Generation;
  }
  if (Generation == 0xFFFFFFFFu) {
    Generation = 0;
  }

  ZeroMem ((VOID *)(UINTN)Base, Size);

  Ring->Version      = SSE42HV_DEBUG_RING_VERSION;
  Ring->HeaderSize   = SSE42HV_DEBUG_RING_HEADER_SIZE;
  Ring->DataSize     = (UINT32)DataSize;
  //
  // v53 (audit F-20): a record may use at most DataSize - 16 bytes, because the
  // wrap path now always leaves a full 16-byte marker at the end.  Clamp to
  // 4096 (the transport's existing cap) and round the limit down to 4 bytes so
  // the align4 Need below can never exceed it.
  //
  Ring->MaxRecord    = ((DataSize - sizeof (SSE42HV_DEBUG_RECORD)) < 4096)
                       ? (UINT32)(DataSize - sizeof (SSE42HV_DEBUG_RECORD))
                       : 4096u;
  Ring->MaxRecord   &= ~3u;
  Ring->Head         = 0;
  Ring->Tail         = 0;
  Ring->Dropped      = 0;
  Ring->DroppedBytes = 0;
  Ring->Lock         = 0;
  Ring->Sequence     = 0;
  Ring->Committed    = 0;
  Ring->LastDropLen  = 0;
  Ring->Generation   = Generation + 1;

  //
  // Magic and READY are published last: the host hook must never look at the
  // data area of a half-initialised header.
  //
  MemoryFence ();
  Ring->Magic = SSE42HV_DEBUG_RING_MAGIC;
  MemoryFence ();
  Ring->Flags = SSE42HV_DEBUG_RING_FLAG_READY;
  MemoryFence ();

  RingBind (Ring, DataSize);
  return TRUE;
}

BOOLEAN
EFIAPI
Sse42HvDebugRingAttach (
  IN EFI_PHYSICAL_ADDRESS  Base,
  IN UINTN                 Size
  )
{
  volatile SSE42HV_DEBUG_RING  *Ring;
  UINTN                         DataSize;

  if (!RingGeometry (Base, Size, &DataSize)) {
    return FALSE;
  }

  Ring = (volatile SSE42HV_DEBUG_RING *)(UINTN)Base;
  if ((Ring->Magic != SSE42HV_DEBUG_RING_MAGIC) ||
      (Ring->Version != SSE42HV_DEBUG_RING_VERSION) ||
      (Ring->HeaderSize != SSE42HV_DEBUG_RING_HEADER_SIZE) ||
      (Ring->DataSize != (UINT32)DataSize) ||
      ((Ring->Flags & SSE42HV_DEBUG_RING_FLAG_READY) == 0))
  {
    return FALSE;
  }

  //
  // Cursors came from the previous arming of this same boot.  Refuse a header
  // whose accounting is inconsistent rather than emit garbage at the host.
  //
  if ((Ring->Tail > Ring->Head) ||
      ((Ring->Head - Ring->Tail) > (UINT64)DataSize))
  {
    return FALSE;
  }

  RingBind (Ring, DataSize);
  return TRUE;
}

VOID
EFIAPI
Sse42HvDebugRingDisarm (
  VOID
  )
{
  mRingReady    = FALSE;
  mRing         = NULL;
  mRingData     = NULL;
  mRingDataMask = 0;
  mRingBase     = 0;
  mRingSize     = 0;
}

BOOLEAN
EFIAPI
Sse42HvDebugRingActive (
  VOID
  )
{
  return mRingReady;
}

EFI_PHYSICAL_ADDRESS
EFIAPI
Sse42HvDebugRingBase (
  VOID
  )
{
  return mRingBase;
}

UINTN
EFIAPI
Sse42HvDebugRingSize (
  VOID
  )
{
  return mRingSize;
}

VOID
EFIAPI
Sse42HvDebugRingAnnounce (
  VOID
  )
{
  UINTN  Index;

  if (!mRingReady || (mRingBase == 0)) {
    return;
  }

  //
  // base first, then size, then the commit byte: the host only adopts the
  // geometry when it sees a valid base/size on the commit write.
  //
  for (Index = 0; Index < 8; Index++) {
    IoWrite8 ((UINT16)(RING_ANNOUNCE_BASE_PORT + Index), (UINT8)(mRingBase >> (Index * 8)));
  }

  for (Index = 0; Index < 4; Index++) {
    IoWrite8 ((UINT16)(RING_ANNOUNCE_SIZE_PORT + Index), (UINT8)(mRingSize >> (Index * 8)));
  }

  IoWrite8 ((UINT16)RING_ANNOUNCE_ACK_PORT, RING_ANNOUNCE_ACK);
}

UINTN
EFIAPI
Sse42HvDebugRingWrite (
  IN CONST UINT8  *Buffer,
  IN UINTN         Length
  )
{
  volatile SSE42HV_DEBUG_RING  *Ring;
  SSE42HV_DEBUG_RECORD         *Record;
  UINT64                        Head;
  UINT64                        Tail;
  UINT32                        Offset;
  UINT32                        Need;
  UINT32                        Pad;
  UINT32                        Total;

  if (!mRingReady || (Buffer == NULL) || (Length == 0)) {
    return Length;
  }

  Ring = mRing;
  if (Ring == NULL) {
    return Length;
  }

  if ((Length + SSE42HV_DEBUG_RING_RECORD_HDR) > (UINTN)Ring->MaxRecord) {
    CountDrop (Length);
    return Length;
  }

  Need = (UINT32)((Length + SSE42HV_DEBUG_RING_RECORD_HDR + 3) & ~((UINTN)3));
  if (Need > Ring->DataSize) {
    CountDrop (Length);
    return Length;
  }

  if (!AcquireLock (&Ring->Lock)) {
    CountDrop (Length);
    return Length;
  }

  //
  // Re-read the cursors under the lock: only this CPU advances Head, but the
  // host advances Tail, and a stale Tail can only make the check stricter.
  //
  Head   = Ring->Head;
  Tail   = Ring->Tail;
  Offset = (UINT32)(Head & mRingDataMask);

  Pad   = 0;
  Total = Need;
  //
  // v53 (audit F-20): leave a FULL RECORD HEADER at the end of the data area
  // before wrapping.  The old condition only wrapped when the record itself
  // crossed DataSize, so a record starting in the last 4/8/12 bytes produced a
  // WRAP marker with TotalLen = Pad = 4/8/12 and the 16-byte header was written
  // past the allocation (v42 fixed the *real* record's masked index, not this).
  // Wrapping when fewer than sizeof(SSE42HV_DEBUG_RECORD) bytes remain keeps
  // every marker's header inside the ring: after each write the offset is either
  // 0 or at most DataSize - 16, so Pad is always >= 16.
  //
  if ((UINT64)Offset + Need >
      (UINT64)Ring->DataSize - sizeof (SSE42HV_DEBUG_RECORD)) {
    Pad   = Ring->DataSize - Offset;
    Total = Need + Pad;
  }

  //
  // Full: Head - Tail is the number of bytes the host has not consumed.
  //
  if ((Head - Tail) + Total > Ring->DataSize) {
    ReleaseLock (&Ring->Lock);
    CountDrop (Length);
    return Length;
  }

  //
  // Invalidate the commit words of the records we are about to reserve BEFORE
  // publishing the new Head.  Without this, a reader that reaches this offset
  // between the Head store and the payload write sees the *previous lap's*
  // committed record (the bytes are old, not yet overwritten) and consumes it:
  // it then advances its cursor past our Head, and the producer's free-space
  // check (Head - Tail, unsigned) underflows and stops logging for good.
  // Measured on the WinPE rig as "[bx ring: unresynchronisable record ...
  // 2396 bytes lost" followed by a wedged ring.
  //
  if (Pad != 0) {
    ((volatile SSE42HV_DEBUG_RECORD *)(mRingData + Offset))->Commit = 0;
  }
  //
  // v42 (audit C): Offset + Pad is exactly DataSize when the record wraps, i.e.
  // mRingData + DataSize - one byte past the data area.  The clear and the
  // record write below must index through the mask like every other address in
  // this file; otherwise the WRAP marker is written correctly at Offset but the
  // real record (header + payload) lands past the allocation, and the previous
  // lap's committed record at offset 0 is never invalidated (the host then
  // consumes stale data and the ring can wedge).
  //
  ((volatile SSE42HV_DEBUG_RECORD *)(mRingData + ((Offset + Pad) & mRingDataMask)))->Commit = 0;
  MemoryFence ();

  Ring->Head = Head + Total;

  //
  // If the record does not fit before the end of the data area, commit a
  // WRAP record first, then write the real record at offset 0.  Commit order
  // matters: a host stopped at Offset must see the WRAP marker before it can
  // step to 0, otherwise it would wait on the (not yet written) record at 0.
  //
  if (Pad != 0) {
    Record = (SSE42HV_DEBUG_RECORD *)(mRingData + Offset);
    Record->TotalLen   = Pad;
    Record->PayloadLen = SSE42HV_DEBUG_RING_PAYLOAD_WRAP;
    Record->Sequence   = 0;
    MemoryFence ();
    Record->Commit = SSE42HV_DEBUG_RING_COMMIT_WRAP;
    MemoryFence ();
  }

  Record = (SSE42HV_DEBUG_RECORD *)(mRingData + ((Offset + Pad) & mRingDataMask));
  Record->TotalLen   = Need;
  Record->PayloadLen = (UINT32)Length;
  Record->Sequence   = Ring->Sequence;
  CopyMem (Record + 1, Buffer, Length);
  if ((Length & 3) != 0) {
    ZeroMem ((UINT8 *)(Record + 1) + Length, 4 - (Length & 3));
  }

  //
  // The commit store is the linearisation point: on x86 the earlier stores are
  // visible to a reader that observes it, and the fence keeps the compiler
  // from moving the payload copy after it.
  //
  MemoryFence ();
  Record->Commit = SSE42HV_DEBUG_RING_COMMIT_MSG;
  MemoryFence ();

  Ring->Sequence  = Ring->Sequence + 1;
  Ring->Committed = Ring->Committed + 1;

  ReleaseLock (&Ring->Lock);
  return Length;
}

// ---------------------------------------------------------------------------
// v42 (audit C): lap-crossing unit test.  See the declaration in
// Sse42HvDebugTransport.h for what it pins and why.
// ---------------------------------------------------------------------------

#define RING_TEST_DATA_SIZE   0x4000u
#define RING_TEST_GUARD_SIZE  0x1000u

STATIC UINT8  mRingTestArea[SSE42HV_DEBUG_RING_HEADER_SIZE + RING_TEST_DATA_SIZE +
                             RING_TEST_GUARD_SIZE] __attribute__((aligned (4096)));
STATIC UINT8  mRingTestBig[4000];
STATIC UINT8  mRingTestSmall[400];

BOOLEAN
EFIAPI
Sse42HvDebugRingSelfTest (
  VOID
  )
{
  volatile SSE42HV_DEBUG_RING     *SavedRing;
  UINT8                           *SavedData;
  UINT32                           SavedMask;
  BOOLEAN                          SavedReady;
  EFI_PHYSICAL_ADDRESS             SavedBase;
  UINTN                            SavedSize;
  volatile SSE42HV_DEBUG_RING     *Ring;
  UINT8                           *Data;
  volatile SSE42HV_DEBUG_RECORD   *Rec;
  UINTN                            i;
  BOOLEAN                          Ok = TRUE;
  UINT64                           ExpectedHead;

  //
  // Never disturb a live production ring: the caller must run this before the
  // transport is armed (DxeMain does).
  //
  if (mRingReady) {
    return TRUE;
  }

  SavedRing  = mRing;
  SavedData  = mRingData;
  SavedMask  = mRingDataMask;
  SavedReady = mRingReady;
  SavedBase  = mRingBase;
  SavedSize  = mRingSize;

  SetMem (mRingTestArea, sizeof (mRingTestArea), 0xA5);
  for (i = 0; i < sizeof (mRingTestBig); i++) {
    mRingTestBig[i] = (UINT8)(i * 7 + 3);
  }
  for (i = 0; i < sizeof (mRingTestSmall); i++) {
    mRingTestSmall[i] = (UINT8)(i * 11 + 5);
  }

  if (!Sse42HvDebugRingArm ((EFI_PHYSICAL_ADDRESS)(UINTN)mRingTestArea,
                            SSE42HV_DEBUG_RING_HEADER_SIZE + RING_TEST_DATA_SIZE)) {
    return FALSE;
  }
  Ring = mRing;
  Data = mRingData;

  //
  // Fill the data area to 16096 of 16384 bytes: a 16-byte record at 0, then four
  // 4000-byte records (Need = align4(len+16) = 4016 each).  The next 400-byte
  // record needs 416 bytes but only 288 remain, so it takes the wrap path
  // (Pad = 288) and its real record belongs at offset 0.
  //
  Sse42HvDebugRingWrite (mRingTestSmall, 16);
  for (i = 0; i < 4; i++) {
    Sse42HvDebugRingWrite (mRingTestBig, sizeof (mRingTestBig));
  }
  //
  // The ring is single-producer with a HOST-owned Tail: the free-space check is
  // (Head - Tail) + Total <= DataSize.  At Head=16096 the wrapping record needs
  // 704 bytes, which would be a legitimate DROP (the ring is full) unless the
  // host has consumed.  Simulate that consumption exactly as the host would:
  // publish Tail = Head.  (Without this the test exercised the drop path and
  // failed its own head expectation - the v42 KAT's first run caught that.)
  //
  Ring->Tail = Ring->Head;
  Sse42HvDebugRingWrite (mRingTestSmall, sizeof (mRingTestSmall));

  if (Ring->Dropped != 0) {
    Ok = FALSE;
  }

  ExpectedHead = 16u + 16u;                 // first record: Need = 16 + 16
  ExpectedHead += 4ull * 4016ull;           // four big records
  ExpectedHead += 416ull + 288ull;          // wrapped record: Need + Pad

  if (Ring->Head != ExpectedHead) {
    Ok = FALSE;
  }

  //
  // The wrap marker at the tail offset must be committed...
  //
  Rec = (volatile SSE42HV_DEBUG_RECORD *)(Data + 16096);
  if ((Rec->PayloadLen != SSE42HV_DEBUG_RING_PAYLOAD_WRAP) ||
      (Rec->Commit != SSE42HV_DEBUG_RING_COMMIT_WRAP) ||
      (Rec->TotalLen != 288)) {
    Ok = FALSE;
  }

  //
  // ...and the real record must be at offset 0, not at Data + DataSize.  Before
  // the audit-C fix this read the previous lap's 16-byte record (or the zeroed
  // arm state) and the record itself was copied into the canary.
  //
  Rec = (volatile SSE42HV_DEBUG_RECORD *)(Data + 0);
  if ((Rec->TotalLen != 416) || (Rec->PayloadLen != sizeof (mRingTestSmall)) ||
      (Rec->Commit != SSE42HV_DEBUG_RING_COMMIT_MSG) ||
      (CompareMem ((UINT8 *)(Rec + 1), mRingTestSmall, sizeof (mRingTestSmall)) != 0)) {
    Ok = FALSE;
  }

  //
  // v53 (audit F-20): SHORT-PAD wrap.  Re-fill to the same 16096-byte offset,
  // then add a 264-byte payload (Need = 280) that, under the old rule, ended
  // exactly at DataSize - 8.  The next 400-byte record then needed 416 bytes,
  // found only 8, and wrote its 16-byte WRAP header 8 bytes past the data area.
  // The new rule wraps the 264-byte record instead (Pad = 288), so the marker
  // is full size and the following record starts at 0 (offset 280 after it).
  //
  Ring->Head = 0;
  Ring->Tail = 0;
  Sse42HvDebugRingWrite (mRingTestSmall, 16);
  for (i = 0; i < 4; i++) {
    Sse42HvDebugRingWrite (mRingTestBig, sizeof (mRingTestBig));
  }
  Ring->Tail = Ring->Head;
  Sse42HvDebugRingWrite (mRingTestBig, 264);          // Need = 280
  Ring->Tail = Ring->Head;
  Sse42HvDebugRingWrite (mRingTestSmall, sizeof (mRingTestSmall));

  //
  // 32 (first small) + 16064 (four big) = 16096; then the 264-byte record
  // wraps: Need 280 + Pad 288 = 568; then the 400-byte record at offset 280
  // needs 416.  Head = 16096 + 568 + 416 = 17080, offset (Head & 0x3FFF) = 696.
  //
  if (Ring->Head != 17080) {
    Ok = FALSE;
  }

  //
  // The marker at 16096 must be a FULL 16-byte-header record: Pad = 288.
  //
  Rec = (volatile SSE42HV_DEBUG_RECORD *)(Data + 16096);
  if ((Rec->PayloadLen != SSE42HV_DEBUG_RING_PAYLOAD_WRAP) ||
      (Rec->Commit != SSE42HV_DEBUG_RING_COMMIT_WRAP) ||
      (Rec->TotalLen != 288)) {
    Ok = FALSE;
  }

  //
  // The two records after the wrap: 264 bytes at 0, 400 bytes at 280.
  //
  Rec = (volatile SSE42HV_DEBUG_RECORD *)(Data + 0);
  if ((Rec->TotalLen != 280) || (Rec->PayloadLen != 264) ||
      (Rec->Commit != SSE42HV_DEBUG_RING_COMMIT_MSG)) {
    Ok = FALSE;
  }
  Rec = (volatile SSE42HV_DEBUG_RECORD *)(Data + 280);
  if ((Rec->TotalLen != 416) || (Rec->PayloadLen != sizeof (mRingTestSmall)) ||
      (Rec->Commit != SSE42HV_DEBUG_RING_COMMIT_MSG)) {
    Ok = FALSE;
  }

  if (Ring->Dropped != 0) {
    Ok = FALSE;
  }

  //
  // The canary immediately after the data area must be untouched.  Offset
  // DataSize is exactly where the unfixed code wrote the record header and
  // payload, so this alone fails the pre-fix implementation.
  //
  for (i = 0; i < RING_TEST_GUARD_SIZE; i++) {
    if (mRingTestArea[SSE42HV_DEBUG_RING_HEADER_SIZE + RING_TEST_DATA_SIZE + i] != 0xA5) {
      Ok = FALSE;
      break;
    }
  }

  Sse42HvDebugRingDisarm ();
  mRing         = SavedRing;
  mRingData     = SavedData;
  mRingDataMask = SavedMask;
  mRingReady    = SavedReady;
  mRingBase     = SavedBase;
  mRingSize     = SavedSize;

  return Ok;

}
