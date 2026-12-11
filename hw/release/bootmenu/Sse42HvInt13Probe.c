/** @file
  Live BIOS INT 13h drive probe for the Sse42Hv boot manager's [D] screen.

  This is a diagnostic, not a block driver.  It calls the BIOS's own INT 13h
  services through the same BaseLib real-mode thunk the firmware's
  Int13BlockIoDxe uses, and reports for every drive number a BIOS may use:

    * AH=15h - what the BIOS says the drive is (absent / floppy / fixed ...);
    * AH=41h - whether EDD is present, its version and the extended-access bit;
    * AH=48h - the EDD sector count and sector size (with an EDD 1.1 retry);
    * AH=08h - the CHS geometry, always asked (a BIOS can answer one and not
               the other);
    * a one-sector read of LBA 0 through AH=42h, falling back to CHS AH=02h,
      with the first four bytes of the sector.

  Why it exists: on the target board the INT13 trace the driver prints at
  dispatch time is painted on VGA rows 20-24 and the menu repaints the screen
  afterwards, so the trace is gone before anyone can photograph it.  This
  screen is opened on demand and reads the BIOS state at that moment, so it
  answers "does this firmware serve the medium through INT13 at all?" without
  a serial port, and independently of whether Int13BlockIoDxe was dispatched.

  The routine is read-only: it resets nothing, writes no sector, and touches
  no CMOS/flash/NVRAM.  The only memory it writes is its own below-1MB buffer
  (the real-mode thunk, the EDD packet and the 512-byte bounce buffer) and the
  BIOS's own stack, exactly as a boot loader's INT 13h call would.

  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Sse42HvInt13Probe.h"

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>



//
// The real-mode thunk gets the same one-page layout Int13BlockIoDxe uses:
// AsmPrepareThunk16's code at the base, the 3-byte INT stub at 0xF00 and the
// stack at the page end, so code and stack are in the same 64 KB block.  The
// EDD packet, parameter block and bounce buffer live in a separate below-1MB
// allocation; keeping them out of the thunk page is what makes the SS:SP
// arithmetic identical to the proven driver.
//
#define INT13_PROBE_PAGES        1
#define INT13_PROBE_DATA_PAGES   2
#define INT13_PROBE_DRIVES       20
#define INT13_PROBE_STUB_OFFSET  0xF00
#define INT13_PROBE_PACKET_OFFSET 0x000
#define INT13_PROBE_PARAM_OFFSET 0x020
#define INT13_PROBE_BOUNCE_OFFSET 0x080
#define INT13_PROBE_STACK_OFFSET 0xFFE

#pragma pack(1)
typedef struct {
  UINT8   Size;
  UINT8   Reserved1;
  UINT8   Blocks;
  UINT8   Reserved2;
  UINT32  SegOffset;
  UINT64  Lba;
  UINT64  Buffer;
} INT13_PROBE_EDD_PACKET;

typedef struct {
  UINT16  Size;
  UINT16  Flags;
  UINT32  Cylinders;
  UINT32  Heads;
  UINT32  SectorsPerTrack;
  UINT64  PhysicalSectors;
  UINT16  BytesPerSector;
  //
  // EDD 3.0 appends the device path of the *hardware* device at 0x1A:
  // one length byte, one flags byte, then the path node bytes.  It is the
  // BIOS's own physical identity for the drive: two drive numbers that alias
  // one medium answer the same path, two different sticks answer different
  // paths.  This is what the boot menu's media identity is built on.
  //
  UINT8   DevicePathLength;
  UINT8   DevicePathFlags;
  UINT8   DevicePath[0x42 - 0x1C];
} INT13_PROBE_EDD_PARAMS;
#pragma pack()

#if defined(SSE42HV_BOOTMENU_INT13_PROBE)
//
// TEST BUILD ONLY: the full drive-number window, used when the re-enumeration
// arm deliberately removes Int13BlockIoDxe and there is no published set to
// probe.  The shipped build probes exactly the drives the driver published.
//
STATIC CONST UINT8  mProbeDrives[INT13_PROBE_DRIVES] = {
  0x00, 0x01, 0x02, 0x03,
  0x80, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
  0x88, 0x89, 0x8A, 0x8B, 0x8C, 0x8D, 0x8E, 0x8F
};
#endif

STATIC THUNK_CONTEXT            mThunk;
STATIC UINT8                    *mLowBuffer;
STATIC UINT8                    *mDataBuffer;
STATIC UINT8                    *mStub;
STATIC INT13_PROBE_EDD_PACKET   *mPacket;
STATIC INT13_PROBE_EDD_PARAMS   *mParams;
STATIC UINT8                    *mBounce;
STATIC IA32_REGISTER_SET        mRealModeState;
STATIC BOOLEAN                  mThunkReady;
STATIC BOOLEAN                  mAttempted;
STATIC BOOLEAN                  mDone;
STATIC BOOLEAN                  mReenumerated;

STATIC CHAR8                    mStatus[64];
STATIC INT13_PROBE_DRIVE        mDrives[INT13_PROBE_DRIVES];
STATIC UINTN                    mDriveCount;
//
// How many real-mode INT 13h calls this probe issued, and which drive numbers
// the firmware's Int13BlockIoDxe published.  Both are the measurement the
// loader-time question needs: on the board every one of these calls is an SMM
// round trip, and the shipped pass used to spend them on absent drive numbers.
//
STATIC UINTN                    mCallCount;
STATIC UINTN                    mPublishedCount;

//
// Int13BlockIoDxe's device-path node (the same GUID Sse42HvBootMenu.c uses).
// It is the only way to know which drive numbers the firmware actually
// published as EFI_BLOCK_IO, which is the set worth probing.
//
STATIC CONST EFI_GUID  mInt13BlockIoGuid = {
  0x6f2a9c14, 0x3b7d, 0x4e58, { 0x9a, 0x61, 0x2c, 0x84, 0x7f, 0x05, 0xd3, 0x11 }
};

/**
  Collect the BIOS drive numbers the firmware's INT13 block driver published.

  The driver's enumeration asks AH=15h/AH=41h/AH=48h for every number it
  publishes, so probing those numbers again is redundant but cheap, while
  probing the 16 absent fixed-disk numbers the driver skipped is what made the
  diagnostic expensive.  A firmware without that driver yields 0 and the caller
  falls back to the full window.

  @param  Drives  Receives the drive numbers, in discovery order.
  @param  Max     Capacity of Drives.
  @return The number written.
**/
STATIC
UINTN
Int13ProbePublishedDrives (
  OUT UINT8  *Drives,
  IN  UINTN  Max
  )
{
  EFI_HANDLE                *Handles;
  UINTN                     Count;
  UINTN                     Index;
  UINTN                     Found;
  UINTN                     Inner;
  EFI_DEVICE_PATH_PROTOCOL  *Node;
  VENDOR_DEVICE_PATH        *Vendor;
  BOOLEAN                   Duplicate;

  Handles = NULL;
  Count   = 0;
  Found   = 0;

  if (EFI_ERROR (gBS->LocateHandleBuffer (
                        ByProtocol,
                        &gEfiBlockIoProtocolGuid,
                        NULL,
                        &Count,
                        &Handles
                        )))
  {
    return 0;
  }

  for (Index = 0; (Index < Count) && (Found < Max); Index++) {
    Node = DevicePathFromHandle (Handles[Index]);
    for ( ; (Node != NULL) && !IsDevicePathEnd (Node); Node = NextDevicePathNode (Node)) {
      if ((DevicePathType (Node) == HARDWARE_DEVICE_PATH) &&
          (DevicePathSubType (Node) == HW_VENDOR_DP) &&
          (DevicePathNodeLength (Node) >= sizeof (VENDOR_DEVICE_PATH) + 1))
      {
        Vendor = (VENDOR_DEVICE_PATH *) Node;
        if (!CompareGuid (&Vendor->Guid, &mInt13BlockIoGuid)) {
          continue;
        }

        Duplicate = FALSE;
        for (Inner = 0; Inner < Found; Inner++) {
          if (Drives[Inner] == *((UINT8 *) Vendor + sizeof (VENDOR_DEVICE_PATH))) {
            Duplicate = TRUE;
            break;
          }
        }

        if (!Duplicate) {
          Drives[Found++] = *((UINT8 *) Vendor + sizeof (VENDOR_DEVICE_PATH));
        }

        break;
      }
    }
  }

  FreePool (Handles);
  mPublishedCount = Found;
  return Found;
}

/**
  How many INT 13h calls the probe issued.  The loader-time measurement uses
  this to separate "our diagnostic multiplied the BIOS round trips" from "the
  firmware is slow on its own".
**/
UINTN
Int13ProbeCallCount (
  VOID
  )
{
  return mCallCount;
}

/**
  Enter real mode and execute one software interrupt.  Same transition the
  firmware's Int13BlockIoDxe uses (AsmThunk16 from BaseLib), with interrupts
  disabled for the duration as the BaseLib contract requires.

  @param  Vector  BIOS interrupt vector (0x13).
  @param  Regs    Register set in and out.

  @retval TRUE   The BIOS returned with CF=0.
  @retval FALSE  The BIOS returned with CF=1.
**/
STATIC
BOOLEAN
Int13ProbeCall (
  IN     UINT8              Vector,
  IN OUT IA32_REGISTER_SET  *Regs
  )
{
  UINTN  Eflags;
  UINT16 StackTop;

  ZeroMem (&mRealModeState, sizeof (mRealModeState));
  mRealModeState.E.EFLAGS.Bits.Reserved_0 = 1;
  mRealModeState.E.EFLAGS.Bits.IOPL       = 3;
  mRealModeState.E.EFLAGS.Bits.IF         = 0;
  mRealModeState.E.EFLAGS.Bits.TF         = 0;
  mRealModeState.E.EFLAGS.Bits.CF         = 0;
  mRealModeState.E.EDI                    = Regs->E.EDI;
  mRealModeState.E.ESI                    = Regs->E.ESI;
  mRealModeState.E.EBP                    = Regs->E.EBP;
  mRealModeState.E.EBX                    = Regs->E.EBX;
  mRealModeState.E.EDX                    = Regs->E.EDX;
  mRealModeState.E.ECX                    = Regs->E.ECX;
  mRealModeState.E.EAX                    = Regs->E.EAX;
  mRealModeState.E.DS                     = Regs->E.DS;
  mRealModeState.E.ES                     = Regs->E.ES;

  //
  // The stack lives at offset 0x1FF0 of the allocation.  SS takes the 64 KB
  // block number of that linear address and SP its offset inside the block,
  // so SS * 16 + SP is the exact linear address; the block is fully inside the
  // allocation because two pages ending at or below 1 MB cannot cross a 64 KB
  // boundary.
  //
  StackTop               = (UINT16) (((UINTN) mLowBuffer + INT13_PROBE_STACK_OFFSET) & 0xFFFF);
  mRealModeState.E.SS    = (UINT16) ((((UINTN) mLowBuffer + INT13_PROBE_STACK_OFFSET) >> 16) << 12);
  mRealModeState.E.ESP   = StackTop;
  mRealModeState.E.CS    = (UINT16) (((UINTN) mStub) >> 4);
  mRealModeState.E.Eip   = (UINT32) (((UINTN) mStub) & 0xF);

  Eflags = AsmReadEflags ();
  DisableInterrupts ();
  mCallCount++;
  AsmThunk16 (&mThunk);

  if ((Eflags & BIT9) != 0) {
    EnableInterrupts ();
  }

  Regs->E.EDI = mRealModeState.E.EDI;
  Regs->E.ESI = mRealModeState.E.ESI;
  Regs->E.EBP = mRealModeState.E.EBP;
  Regs->E.EBX = mRealModeState.E.EBX;
  Regs->E.EDX = mRealModeState.E.EDX;
  Regs->E.ECX = mRealModeState.E.ECX;
  Regs->E.EAX = mRealModeState.E.EAX;
  Regs->E.DS  = mRealModeState.E.DS;
  Regs->E.ES  = mRealModeState.E.ES;
  CopyMem (&Regs->E.EFLAGS, &mRealModeState.E.EFLAGS, sizeof (UINT32));
  Regs->E.EFLAGS.Bits.CF = (Regs->E.EFLAGS.Bits.CF != 0);

  return (BOOLEAN) (Regs->E.EFLAGS.Bits.CF == 0);
}

/**
  Prepare the below-1MB buffer and the real-mode transition code once.

  @retval TRUE   The probe can call INT 13h.
  @retval FALSE  No low memory or the thunk could not be prepared.
**/
STATIC
BOOLEAN
Int13ProbeInit (
  VOID
  )
{
  EFI_STATUS            Status;
  EFI_PHYSICAL_ADDRESS  Base;
  UINT32                RealModeBufferSize;
  UINT32                ExtraStackSize;
  UINTN                 Size;
  UINT8                 *Cursor;

  if (mAttempted) {
    return mThunkReady;
  }

  mAttempted = TRUE;
  Size       = EFI_PAGES_TO_SIZE (INT13_PROBE_PAGES);


  if (mLowBuffer == NULL) {
    Base = 0x100000;
    Status = gBS->AllocatePages (
                    AllocateMaxAddress,
                    EfiBootServicesData,
                    INT13_PROBE_PAGES,
                    &Base
                    );
    if (EFI_ERROR (Status)) {
      AsciiSPrint (mStatus, sizeof (mStatus), "no thunk memory below 1 MB (%r)", Status);
      return FALSE;
    }

    mLowBuffer = (UINT8 *) (UINTN) Base;
    ZeroMem (mLowBuffer, Size);
  }

  if (mDataBuffer == NULL) {
    Base = 0x100000;
    Status = gBS->AllocatePages (
                    AllocateMaxAddress,
                    EfiBootServicesData,
                    INT13_PROBE_DATA_PAGES,
                    &Base
                    );
    if (EFI_ERROR (Status)) {
      AsciiSPrint (mStatus, sizeof (mStatus), "no data memory below 1 MB (%r)", Status);
      return FALSE;
    }

    mDataBuffer = (UINT8 *) (UINTN) Base;
    ZeroMem (mDataBuffer, EFI_PAGES_TO_SIZE (INT13_PROBE_DATA_PAGES));
  }

  AsmGetThunk16Properties (&RealModeBufferSize, &ExtraStackSize);
  if ((UINTN) RealModeBufferSize + (UINTN) ExtraStackSize > EFI_PAGES_TO_SIZE (INT13_PROBE_PAGES)) {
    AsciiSPrint (mStatus, sizeof (mStatus), "thunk needs %d bytes, buffer is %d",
                 (UINT32) (RealModeBufferSize + ExtraStackSize), (UINT32) Size);
    return FALSE;
  }

  mThunk.RealModeBuffer     = mLowBuffer;
  mThunk.RealModeBufferSize = EFI_PAGES_TO_SIZE (INT13_PROBE_PAGES);
  mThunk.ThunkAttributes    = 0;
  AsmPrepareThunk16 (&mThunk);
  //
  // AsmThunk16() reads the register set from RealModeState; AsmPrepareThunk16()
  // does not initialise the pointer, so leaving it NULL makes the first call
  // read address 0 - the hang this probe originally caused on the first CI
  // arm.  It is set once; Int13ProbeCall() overwrites the structure per call.
  //
  mThunk.RealModeState = &mRealModeState;

  mStub   = mLowBuffer + INT13_PROBE_STUB_OFFSET;
  mPacket = (INT13_PROBE_EDD_PACKET *) (mDataBuffer + INT13_PROBE_PACKET_OFFSET);
  mParams = (INT13_PROBE_EDD_PARAMS *) (mDataBuffer + INT13_PROBE_PARAM_OFFSET);
  mBounce = mDataBuffer + INT13_PROBE_BOUNCE_OFFSET;

  //
  // Two useful constants for the reader: the stub is an INT instruction plus
  // RETF, so the real-mode handler returns to our transition path.  The
  // interrupt vector is written per call.
  //
  Cursor    = mStub;
  Cursor[0] = 0xCD;
  Cursor[1] = 0x13;
  Cursor[2] = 0xCB;

  mThunkReady = TRUE;
  AsciiSPrint (mStatus, sizeof (mStatus), "ok buffer=0x%lx", (UINT64) (UINTN) mLowBuffer);
  return TRUE;
}

/**
  One INT 13h AH=15h call.

  @param  Drive  BIOS drive number.
  @param  Result Probe row.
**/
STATIC
VOID
Int13ProbeType (
  IN     UINT8              Drive,
  IN OUT INT13_PROBE_DRIVE  *Result
  )
{
  IA32_REGISTER_SET  Regs;

  ZeroMem (&Regs, sizeof (Regs));
  Regs.H.AH = 0x15;
  Regs.H.DL = Drive;
  Result->TypeKnown = Int13ProbeCall (0x13, &Regs);
  Result->Type      = Result->TypeKnown ? Regs.H.AH : 0xFF;
}

/**
  One INT 13h AH=41h call.

  @param  Drive  BIOS drive number.
  @param  Result Probe row.
**/
STATIC
VOID
Int13ProbeExtensions (
  IN     UINT8              Drive,
  IN OUT INT13_PROBE_DRIVE  *Result
  )
{
  IA32_REGISTER_SET  Regs;

  ZeroMem (&Regs, sizeof (Regs));
  Regs.H.AH = 0x41;
  Regs.X.BX = 0x55AA;
  Regs.H.DL = Drive;
  Result->EddAnswered = Int13ProbeCall (0x13, &Regs);
  Result->EddSignature = (BOOLEAN) (Result->EddAnswered && (Regs.X.BX == 0xAA55));
  if (Result->EddSignature) {
    Result->EddVersion = Regs.H.AH;
    Result->Extended   = (BOOLEAN) ((Regs.X.CX & 1) != 0);
  }
}

/**
  FNV-1a.  The medium identity: a 64-bit value with no allocation and the same
  result on the board and in Bochs.
**/
STATIC
UINT64
Int13ProbeHash (
  IN CONST VOID  *Buffer,
  IN UINTN       Length
  )
{
  CONST UINT8  *Bytes;
  UINT64       Hash;
  UINTN        Index;

  Bytes = (CONST UINT8 *) Buffer;
  Hash  = 0xcbf29ce484222325ULL;
  for (Index = 0; Index < Length; Index++) {
    Hash ^= Bytes[Index];
    Hash *= 0x100000001b3ULL;
  }

  return Hash;
}

/**
  One INT 13h AH=48h call, with an EDD 1.1 retry when the BIOS rejects the
  EDD 3.0 buffer size.  A few AMI implementations answer AH=01 to a size other
  than 0x1A; retrying with 0x1A costs one call and can be the difference
  between a usable sector count and a CHS guess.

  @param  Drive  BIOS drive number.
  @param  Result Probe row.
**/
STATIC
VOID
Int13ProbeParameters (
  IN     UINT8              Drive,
  IN OUT INT13_PROBE_DRIVE  *Result
  )
{
  IA32_REGISTER_SET  Regs;
  UINT16             Sizes[2];
  UINTN              Index;

  Sizes[0] = (UINT16) sizeof (INT13_PROBE_EDD_PARAMS);   // 0x42, EDD 3.0
  Sizes[1] = 0x1A;                                        // EDD 1.1
  Result->ParamsTried = TRUE;

  for (Index = 0; Index < ARRAY_SIZE (Sizes); Index++) {
    ZeroMem (mParams, sizeof (*mParams));
    mParams->Size = Sizes[Index];

    ZeroMem (&Regs, sizeof (Regs));
    Regs.H.AH = 0x48;
    Regs.H.DL = Drive;
    Regs.E.DS = (UINT16) (((UINTN) mParams) >> 4);
    Regs.X.SI = (UINT16) (((UINTN) mParams) & 0xF);
    if (!Int13ProbeCall (0x13, &Regs) || (Regs.H.AH != 0x00)) {
      Result->ParamsStatus = Regs.H.AH;
      continue;
    }

    Result->ParamsStatus = 0;
    Result->SectorCount  = mParams->PhysicalSectors;
    Result->SectorSize   = mParams->BytesPerSector;
    if (Result->SectorSize == 0) {
      Result->SectorSize = 512;
    }
    Result->ParamsOk = (BOOLEAN) ((Result->SectorCount != 0) &&
                                  (Result->SectorSize >= 512) &&
                                  (Result->SectorSize <= 4096) &&
                                  ((Result->SectorSize & (Result->SectorSize - 1)) == 0));
    Result->ParamsSizeUsed = Sizes[Index];
    //
    // EDD 3.0 only: the device path is at 0x1A of the 0x42-byte answer.
    // A path length outside the answer (or inside the table) is not used:
    // an unknown identity must not make two media look the same.
    //
    Result->MediaPathLength = 0;
    Result->MediaPathFlags  = 0;
    Result->MediaHash       = 0;
    if (Sizes[Index] == 0x42) {
      Result->MediaPathLength = mParams->DevicePathLength;
      Result->MediaPathFlags  = mParams->DevicePathFlags;
      if ((mParams->DevicePathLength >= 4) &&
          (mParams->DevicePathLength <= sizeof (mParams->DevicePath)))
      {
        Result->MediaHash = Int13ProbeHash (
                              mParams->DevicePath,
                              mParams->DevicePathLength
                              );
      }
    }
    return;
  }
}

/**
  One INT 13h AH=08h call: CHS geometry.

  @param  Drive  BIOS drive number.
  @param  Result Probe row.
**/
STATIC
VOID
Int13ProbeGeometry (
  IN     UINT8              Drive,
  IN OUT INT13_PROBE_DRIVE  *Result
  )
{
  IA32_REGISTER_SET  Regs;

  ZeroMem (&Regs, sizeof (Regs));
  Regs.H.AH = 0x08;
  Regs.H.DL = Drive;
  if (!Int13ProbeCall (0x13, &Regs) || (Regs.H.AH != 0x00)) {
    Result->GeomStatus = Regs.H.AH;
    return;
  }

  Result->Cylinders = (UINT16) ((((UINT16) Regs.H.CL & 0xC0) << 2) | Regs.H.CH);
  Result->Heads     = Regs.H.DH;
  Result->Sectors   = (UINT8) (Regs.H.CL & 0x3F);
  Result->GeomOk    = (BOOLEAN) (Result->Sectors != 0);
}

/**
  Read LBA 0 into the bounce buffer: AH=42h when EDD is usable, otherwise (or
  when the extended read fails) AH=02h CHS cylinder 0, head 0, sector 1.

  @param  Drive  BIOS drive number.
  @param  Result Probe row.
  @param  After  FALSE for the first pass, TRUE for the pass after the resets.
**/
STATIC
VOID
Int13ProbeReadZero (
  IN     UINT8              Drive,
  IN OUT INT13_PROBE_DRIVE  *Result,
  IN     BOOLEAN            After
  )
{
  IA32_REGISTER_SET  Regs;
  UINTN              Segment;
  UINTN              Offset;
  UINT8              *Kind;
  UINT8              *Status;
  UINT8              *First;

  Kind   = After ? &Result->AfterKind : &Result->ReadKind;
  Status = After ? &Result->AfterStatus : &Result->ReadStatus;
  First  = After ? Result->AfterFirstBytes : Result->FirstBytes;

  *Kind  = 0;
  ZeroMem (mBounce, 512);

  //
  // Never read a floppy-type drive (AH=15h type 1/2): with no medium in the
  // drive, SeaBIOS's floppy handler can spin for its motor timeout and the
  // menu's start-up would wait for it.  A USB stick the BIOS calls a floppy is
  // reported by its AH=15h/41h/48h facts; the block driver's own enumeration
  // is the place that decides whether it is usable.
  //
  if (Result->TypeKnown &&
      ((Result->Type == 0x01) || (Result->Type == 0x02)))
  {
    return;
  }

  //
  // Do not read a drive number the BIOS does not even claim.  AH=02h on an
  // absent drive can spin for its timeout, and four of those turn the menu's
  // start-up into a multi-second wait.  A silent number is reported as
  // "r=--/--", which is the truthful answer.  A real fixed disk (type 3/4)
  // without EDD still gets the CHS read, exactly the population
  // Int13BlockIoDxe serves on its CHS path.
  //
  if (!Result->ParamsOk &&
      !(Result->TypeKnown && (Result->Type >= 0x03)))
  {
    return;
  }

  if (Result->EddSignature && Result->Extended) {
    ZeroMem (mPacket, sizeof (*mPacket));
    mPacket->Size      = (UINT8) sizeof (*mPacket);
    mPacket->Blocks    = 1;
    mPacket->Lba       = 0;
    Segment            = ((UINTN) mBounce) >> 4;
    Offset             = ((UINTN) mBounce) & 0xF;
    mPacket->SegOffset = (UINT32) ((Segment << 16) | Offset);
    mPacket->Buffer    = (UINT64) (UINTN) mBounce;

    ZeroMem (&Regs, sizeof (Regs));
    Regs.H.AH = 0x42;
    Regs.H.DL = Drive;
    Regs.E.DS = (UINT16) (((UINTN) mPacket) >> 4);
    Regs.X.SI = (UINT16) (((UINTN) mPacket) & 0xF);
    if (Int13ProbeCall (0x13, &Regs)) {
      *Kind   = 0x42;
      *Status = 0;
      CopyMem (First, mBounce, 4);
      return;
    }
    *Status = Regs.H.AH;
  }

  if (Result->GeomOk) {
    ZeroMem (&Regs, sizeof (Regs));
    Regs.H.AH = 0x02;
    Regs.H.AL = 1;
    Regs.H.CH = 0;
    Regs.H.CL = 1;
    Regs.H.DH = 0;
    Regs.H.DL = Drive;
    Regs.E.ES = (UINT16) (((UINTN) mBounce) >> 4);
    Regs.X.BX = (UINT16) (((UINTN) mBounce) & 0xF);
    if (Int13ProbeCall (0x13, &Regs)) {
      *Kind   = 0x02;
      *Status = 0;
      CopyMem (First, mBounce, 4);
      return;
    }
    *Status = Regs.H.AH;
  }
}

/**
  Issue the BIOS's own re-scan primitives for one drive that was not readable:
  AH=00h (reset disk system), AH=11h (recalibrate), AH=0Dh (reset fixed disk,
  fixed drives only) and AH=15h (get drive type).  The point is to measure
  whether any of them makes the drive appear; a BIOS that never re-enumerates
  will answer the same before and after.

  @param  Drive  BIOS drive number.
  @param  Result Probe row (ResetIssued/ResetStatus).
**/
STATIC
VOID
Int13ProbeReset (
  IN     UINT8              Drive,
  IN OUT INT13_PROBE_DRIVE  *Result
  )
{
  IA32_REGISTER_SET  Regs;
  UINTN              Index;

  Result->ResetIssued = TRUE;

  for (Index = 0; Index < 4; Index++) {
    ZeroMem (&Regs, sizeof (Regs));
    switch (Index) {
      case 0:
        Regs.H.AH = 0x00;             // reset disk system
        break;
      case 1:
        Regs.H.AH = 0x11;             // recalibrate
        break;
      case 2:
        if (Drive < 0x80) {
          continue;
        }
        Regs.H.AH = 0x0D;             // reset fixed disk
        break;
      default:
        Regs.H.AH = 0x15;             // get drive type
        break;
    }
    Regs.H.DL = Drive;
    Int13ProbeCall (0x13, &Regs);
    if ((Result->ResetStatus == 0) && (Regs.H.AH != 0)) {
      Result->ResetStatus = Regs.H.AH;
    }
  }
}

/**
  Probe every drive number in the enumeration window, then test re-enumeration
  and fill the static table.  Safe to call repeatedly: the table is rebuilt
  each time and the below-1MB buffer and thunk are prepared once.

  The boot volume is never reset: only a drive that could NOT be read in the
  first pass gets AH=00h/11h/0Dh/15h, so a diagnostic cannot take the medium
  that booted the machine away from it.  The second pass then re-reads LBA 0
  on every drive and the two readable sets are reported.

  Cost, and why this pass is bounded: every call below is a real-mode thunk,
  and on the target board the BIOS services it through SMM, so each call is a
  system-management round trip.  The shipped pass asked AH=15h, AH=41h, AH=48h
  and AH=08h plus two read attempts on EACH of twenty drive numbers - about a
  hundred calls, most of them for drives the BIOS had just said were absent.
  Two rules replace that:

    1. when Int13BlockIoDxe published drives, probe exactly those (it already
       asked AH=15h/41h/48h for each); the full window is only the fallback for
       a firmware where the driver is absent;
    2. even in the fallback, a number the BIOS calls ABSENT (AH=15h type 0 with
       no EDD answer) costs two calls and is not asked for geometry or read.
**/
VOID
Int13ProbeRun (
  VOID
  )
{
  UINT8  Drives[INT13_PROBE_DRIVES];
  UINTN  DriveCount;
  UINTN  Index;
  UINT8  Drive;

  if (mDone) {
    return;
  }
  mDone = TRUE;

  mDriveCount = 0;
  ZeroMem (mDrives, sizeof (mDrives));

  if (!Int13ProbeInit ()) {
    return;
  }

  DriveCount = Int13ProbePublishedDrives (Drives, ARRAY_SIZE (Drives));
  if (DriveCount == 0) {
#if defined(SSE42HV_BOOTMENU_INT13_PROBE)
    //
    // TEST BUILD ONLY: no Int13BlockIoDxe published a drive, so fall back to
    // the full enumeration window.  This is what the re-enumeration arm needs
    // when it deliberately removes the driver.
    //
    for (Index = 0; Index < ARRAY_SIZE (mProbeDrives); Index++) {
      Drives[Index] = mProbeDrives[Index];
    }

    DriveCount = ARRAY_SIZE (mProbeDrives);
#else
    //
    // No INT13 block driver: this firmware has no BIOS disk view to probe (a
    // pure UEFI firmware such as OVMF).  Calling INT 13h here would jump into
    // whatever the IVT holds, so the shipped diagnostic must NOT try: the row
    // count is zero and the page says why.  On the target board the driver is
    // in the firmware volume and publishes at least the boot drive, so this
    // branch is the UEFI-firmware case only.
    //
    AsciiSPrint (
      mStatus,
      sizeof (mStatus),
      "skipped: no INT13 block driver (this firmware has no BIOS disk view)"
      );
    return;
#endif
  }

  for (Index = 0; Index < DriveCount; Index++) {
    Drive = Drives[Index];
    ZeroMem (&mDrives[mDriveCount], sizeof (mDrives[mDriveCount]));
    mDrives[mDriveCount].Drive = Drive;

    Int13ProbeType (Drive, &mDrives[mDriveCount]);
    Int13ProbeExtensions (Drive, &mDrives[mDriveCount]);

    //
    // A number the BIOS says is absent and that has no EDD answer is not going
    // to read a sector.  Two calls and move on - the diagnostics page names it
    // as `t00 e--` instead of spending five more SMM trips on it.
    //
    if (!mDrives[mDriveCount].EddAnswered &&
        mDrives[mDriveCount].TypeKnown &&
        (mDrives[mDriveCount].Type == 0))
    {
      mDriveCount++;
      continue;
    }

    if (mDrives[mDriveCount].EddSignature && mDrives[mDriveCount].Extended) {
      Int13ProbeParameters (Drive, &mDrives[mDriveCount]);
    }
    //
    // AH=08h is asked only when EDD did not already describe the drive, and
    // never for a floppy-type number: SeaBIOS's AH=08h on an absent floppy can
    // spin waiting for the controller, which is exactly the hang the first
    // CI arm hit.  The driver's own enumeration makes the same distinction.
    //
    if (!mDrives[mDriveCount].ParamsOk &&
        !(mDrives[mDriveCount].TypeKnown && (mDrives[mDriveCount].Type <= 0x02)))
    {
      Int13ProbeGeometry (Drive, &mDrives[mDriveCount]);
    }

    Int13ProbeReadZero (Drive, &mDrives[mDriveCount], FALSE);

    mDriveCount++;
  }

  AsciiSPrint (
    mStatus,
    sizeof (mStatus),
    "ok drives=%d published=%d calls=%d",
    (UINT32) mDriveCount,
    (UINT32) mPublishedCount,
    (UINT32) mCallCount
    );
}

/**
  The re-enumeration half, kept separate from the first pass because it is only
  safe before VMXON: it issues AH=00h/11h/0Dh/15h on the drives the BIOS claims
  but could not read, then reads sector 0 again on every drive.  It must not be
  called after the hypervisor's entry point executed VMXON (real-mode
  transitions are not available in VMX operation), so the menu gates it on
  !HypervisorActive().
**/
VOID
Int13ProbeReenumerate (
  VOID
  )
{
  UINTN  Index;

  if (mReenumerated || !mDone) {
    return;
  }
  mReenumerated = TRUE;

  for (Index = 0; Index < mDriveCount; Index++) {
    //
    // Reset only a drive the BIOS actually claims (a type or an EDD answer)
    // but cannot read.  A completely silent drive number is not going to
    // re-appear because of a reset, and probing 16 absent numbers with four
    // INT 13h calls each is what turns a diagnostic into a long boot on a
    // real BIOS.
    //
    if ((mDrives[Index].ReadKind == 0) &&
        (mDrives[Index].EddAnswered ||
         (mDrives[Index].TypeKnown && (mDrives[Index].Type != 0))))
    {
      Int13ProbeReset (mDrives[Index].Drive, &mDrives[Index]);
    }
  }

  for (Index = 0; Index < mDriveCount; Index++) {
    Int13ProbeReadZero (mDrives[Index].Drive, &mDrives[Index], TRUE);
  }
}

/**
  TRUE once the reset/second-read pass has run.
**/
BOOLEAN
Int13ProbeReenumerated (
  VOID
  )
{
  return mReenumerated;
}

/**
  TRUE when the resets changed the set of drives whose LBA 0 is readable.
**/
BOOLEAN
Int13ProbeResetChanged (
  VOID
  )
{
  UINTN  Index;

  for (Index = 0; Index < mDriveCount; Index++) {
    if ((mDrives[Index].ReadKind != 0) != (mDrives[Index].AfterKind != 0)) {
      return TRUE;
    }
  }

  return FALSE;
}

/**
  "d00 d80" (or "none") for the first or the post-reset pass.
**/
VOID
Int13ProbeReadableText (
  IN  BOOLEAN  After,
  OUT CHAR8    *Text,
  IN  UINTN    Size
  )
{
  UINTN  Index;
  UINTN  Used;
  UINTN  Length;

  Text[0] = '\0';
  Used    = 0;

  if (After && !mReenumerated) {
    AsciiSPrint (Text, Size, "not run");
    return;
  }

  for (Index = 0; Index < mDriveCount; Index++) {
    if ((After ? mDrives[Index].AfterKind : mDrives[Index].ReadKind) == 0) {
      continue;
    }

    Length = AsciiStrLen (Text);
    if (Length + 8 >= Size) {
      break;
    }

    AsciiSPrint (
      Text + Length,
      Size - Length,
      "%a%02x",
      (Used == 0) ? "d" : " d",
      (UINT32) mDrives[Index].Drive
      );
    Used++;
  }

  if (Used == 0) {
    AsciiSPrint (Text, Size, "none");
  }
}

/**
  Number of rows the last Int13ProbeRun() filled.
**/
UINTN
Int13ProbeCount (
  VOID
  )
{
  return mDriveCount;
}

/**
  The EDD 3.0 device-path hash of one probed drive.  This is the BIOS's own
  physical identity for the medium behind the drive number: two drive numbers
  that alias one stick answer the same path; two different sticks answer
  different paths.  Returns 0 when the BIOS did not answer a usable path.
**/
UINT64
Int13ProbeMediaHash (
  IN UINT8  Drive
  )
{
  UINTN  Index;

  for (Index = 0; Index < mDriveCount; Index++) {
    if (mDrives[Index].Drive == Drive) {
      return mDrives[Index].MediaHash;
    }
  }

  return 0;
}

/**
  Length of the EDD 3.0 device path the BIOS answered for Drive, or 0.
**/
UINT8
Int13ProbeMediaPathLength (
  IN UINT8  Drive
  )
{
  UINTN  Index;

  for (Index = 0; Index < mDriveCount; Index++) {
    if (mDrives[Index].Drive == Drive) {
      return mDrives[Index].MediaPathLength;
    }
  }

  return 0;
}

/**
  One row of the last probe.
**/
CONST INT13_PROBE_DRIVE *
Int13ProbeAt (
  IN UINTN  Index
  )
{
  if (Index >= mDriveCount) {
    return NULL;
  }
  return &mDrives[Index];
}

/**
  TRUE once Int13ProbeRun() has filled the table (even if the thunk failed);
  the [D] screen only displays, it never calls INT 13h after VMXON.
**/
BOOLEAN
Int13ProbeDone (
  VOID
  )
{
  return mDone;
}

/**
  Why Int13ProbeRun() produced no rows; "ok ..." when the thunk is ready.
**/
CONST CHAR8 *
Int13ProbeStatus (
  VOID
  )
{
  return mStatus;
}
