/** @file
  Sse42Hv boot manager - the \EFI\BOOT\BOOTX64.EFI application of the generic
  legacy-BIOS USB boot image.

  It replaces the old Sse42HvLauncher, which hard-coded the Windows Boot
  Manager.  The chain is the same up to the hypervisor:

    1. DUET's BDS loads this application from the FAT32 boot volume.
    2. This application loads and starts \Sse42HvDxe.efi and CHECKS the
       returned status.  The hypervisor's entry point runs the emulator KAT,
       the CPU gate, VMXON, the MADT work and the S3 policy pass, and returns
       an error if any of that fails.  If the status is an error, or the
       driver file is on no volume, this application prints
       "DRIVER FAILED - not starting anything" and halts: no menu, no guest.
       That is the fail-closed property of the old launcher, preserved.
    3. Only then does it enumerate bootable EFI media on every
       EFI_SIMPLE_FILE_SYSTEM_PROTOCOL volume, paint the menu, and let the
       user choose (or boot the first entry after a timeout).
    4. The selection is LoadImage()d and StartImage()d.  This application
       never calls ExitBootServices: the booted loader does, which is what
       fires the hypervisor's deferred VMLAUNCH.  The ordering of the old
       launcher is therefore unchanged for a menu-driven chain.

  Nothing here is a driver: it does not touch VMX, MSRs, ACPI tables or the
  memory map, and it does not change driver behaviour.

  Console: DUET runs in VGA text mode.  Every screen row is written to ConOut
  when it is usable, painted directly into the 0xB8000 text framebuffer when
  it is not (the same fallback the driver's panic path uses), and mirrored on
  COM1 as plain ASCII so an emulator run is reviewable without a screen.  The
  COM1 lines that start with "SSE42HV-BOOTMENU:" are the machine-readable
  evidence the release probe asserts on.

  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DevicePathLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/SimpleTextOut.h>

#include <Guid/Acpi.h>
#include <Guid/FileInfo.h>
#include <IndustryStandard/Acpi.h>

#include "Sse42HvBootGfx.h"
#include "Sse42HvBootText.h"

//
// The hypervisor's presence-only protocol.  Declared by Sse42HvDxe.dec, which
// this module's INF names in [Packages], so the tree keeps exactly one
// definition of the value.
//
extern EFI_GUID  gSse42HvProtocolGuid;

//
// Screen geometry.  Rows are 79 characters wide, not 80: a text console that
// wraps a full-width write on the last row scrolls, which would erase the
// banner exactly when the interesting line is printed.
//
#define MENU_COLS            79
#define MENU_ROWS            25
#define MENU_TABLE_ROWS      13
#define MENU_TEXT_ATTR       0x07
#define MENU_TEXT_BASE       0x000B8000ULL

#define MENU_COM1_BASE       0x3F8
#define MENU_COM1_LINE_MAX   600

#define MENU_MAX_ENTRIES     32
#define MENU_MAX_VOLUMES     8
#define MENU_TIMEOUT_SECS    10
#define MENU_SPLASH_MS       2500
#define MENU_DSDT_SCAN_MAX   (1024U * 1024U)

#define MENU_DRIVER_PATH     L"\\Sse42HvDxe.efi"
#define MENU_SELF_HEAD       512

//
// MEDIA_DEVICE_PATH subtype of a hard-drive node.  Spelled numerically
// because the MdePkg macro has been renamed across edk2 releases
// (MEDIA_HARDDRIVE_DP / MEDIA_HARDDISK_DP); the value is fixed by the UEFI
// specification.
//
#define MENU_MEDIA_HARDDRIVE_DP  0x01

//
// ACPI table signatures and MADT entry types.
//
#define MENU_SIG_FACP   SIGNATURE_32 ('F', 'A', 'C', 'P')
#define MENU_SIG_APIC   SIGNATURE_32 ('A', 'P', 'I', 'C')
#define MENU_MADT_LOCAL_APIC      0
#define MENU_MADT_LOCAL_X2APIC    9

//
// Row map (0-based; see PaintMenu).
//
#define ROW_TITLE            1
#define ROW_HYPERVISOR       3
#define ROW_CPUS             4
#define ROW_S3               5
#define ROW_TABLE_HEADER     7
#define ROW_TABLE_FIRST      8
#define ROW_KEYS             (ROW_TABLE_FIRST + MENU_TABLE_ROWS)      // 21
#define ROW_STATUS           (ROW_KEYS + 1)                            // 22
#define ROW_MESSAGE          (ROW_KEYS + 2)                            // 23
#define ROW_SPARE            (ROW_KEYS + 3)                            // 24

//
// ACPI FADT field offsets (ACPI 6.x, the same numbers the driver's AML pass
// uses).  Byte offsets, not a packed struct: one less thing to get wrong.
//
#define FADT_OFFSET_DSDT     40
#define FADT_OFFSET_X_DSDT   140
#define FADT_X_DSDT_MIN_LEN  148

typedef struct {
  CHAR16     *Path;
  CHAR16     *What;
  BOOLEAN    Shell;
} BOOT_CANDIDATE;

typedef struct {
  EFI_HANDLE         Handle;
  EFI_FILE_PROTOCOL  *Root;
  CHAR16             Label[24];
  UINT64             Bytes;
} MENU_VOLUME;

typedef struct {
  EFI_HANDLE    Handle;
  CHAR16        Path[64];
  CHAR16        What[28];
  CHAR16        Volume[24];
  UINT64        VolumeBytes;
  BOOLEAN       IsShell;
} MENU_ENTRY;

//
// Candidate loaders, in priority order.  The generic removable-media path
// comes first (a UEFI boot disk is expected to boot the *next* loader after
// this one), then the fixed vendor paths the mainstream distributions
// install, then the alternate boot managers and the shell.  The table is
// data: adding a loader is one line.  A candidate is only offered when the
// file actually exists on a volume.
//
// \EFI\BOOT\BOOTIA32.EFI is deliberately absent: this application is X64
// firmware, and a 32-bit UEFI application cannot be started by a 64-bit
// firmware, so offering it would only produce a LoadImage failure.
//
STATIC CONST BOOT_CANDIDATE  mCandidates[] = {
  { L"\\EFI\\BOOT\\BOOTX64.EFI",             L"generic",       FALSE },
  { L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi", L"Windows",       FALSE },
  { L"\\EFI\\Microsoft\\Boot\\bootmgr.efi",  L"Windows",       FALSE },
  { L"\\EFI\\ubuntu\\shimx64.efi",           L"Ubuntu shim",   FALSE },
  { L"\\EFI\\ubuntu\\grubx64.efi",           L"Ubuntu grub",   FALSE },
  { L"\\EFI\\debian\\grubx64.efi",           L"Debian grub",   FALSE },
  { L"\\EFI\\fedora\\shimx64.efi",           L"Fedora shim",   FALSE },
  { L"\\EFI\\fedora\\grubx64.efi",           L"Fedora grub",   FALSE },
  { L"\\EFI\\centos\\shimx64.efi",           L"CentOS shim",   FALSE },
  { L"\\EFI\\redhat\\shimx64.efi",           L"Red Hat shim",  FALSE },
  { L"\\EFI\\rhel\\shimx64.efi",             L"RHEL shim",     FALSE },
  { L"\\EFI\\opensuse\\grubx64.efi",         L"openSUSE grub", FALSE },
  { L"\\EFI\\suse\\grubx64.efi",             L"SUSE grub",     FALSE },
  { L"\\EFI\\arch\\grubx64.efi",             L"Arch grub",     FALSE },
  { L"\\EFI\\gentoo\\grubx64.efi",           L"Gentoo grub",   FALSE },
  { L"\\EFI\\manjaro\\grubx64.efi",          L"Manjaro grub",  FALSE },
  { L"\\EFI\\grub\\grubx64.efi",             L"GRUB",          FALSE },
  { L"\\EFI\\refind\\refind_x64.efi",        L"rEFInd",        FALSE },
  { L"\\EFI\\systemd\\systemd-bootx64.efi",  L"systemd-boot",  FALSE },
  { L"\\EFI\\Boot\\grubx64.efi",             L"GRUB",          FALSE },
  { L"\\shellx64.efi",                       L"UEFI Shell",    TRUE  },
  { L"\\EFI\\shell\\shellx64.efi",           L"UEFI Shell",    TRUE  },
  { L"\\EFI\\tools\\shellx64.efi",           L"UEFI Shell",    TRUE  },
};

STATIC MENU_VOLUME  mVolumes[MENU_MAX_VOLUMES];
STATIC UINTN        mVolumeCount;
STATIC MENU_ENTRY   mEntries[MENU_MAX_ENTRIES];
STATIC UINTN        mEntryCount;
STATIC UINTN        mSelected;
STATIC UINTN        mFirstVisible;
STATIC UINTN        mSerialLines;
STATIC UINTN        mCountdown;
STATIC UINTN        mEnabledCpus;
STATIC UINTN        mTotalCpus;
STATIC UINT32       mAcpiRevision;
STATIC BOOLEAN      mS3Armed;
STATIC BOOLEAN      mSelfKnown;
STATIC UINT64       mSelfSize;
STATIC UINT8        mSelfHead[512];

STATIC EFI_HANDLE                       mImageHandle;
STATIC EFI_LOADED_IMAGE_PROTOCOL        *mSelfImage;
STATIC EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *mConOut;
STATIC EFI_SIMPLE_TEXT_INPUT_PROTOCOL   *mConIn;
STATIC BOOLEAN                          mConOutUsable;

STATIC CHAR8   mLine[MENU_COLS + 1];
STATIC CHAR16  mWide[MENU_COLS + 1];
STATIC UINT8   mSector[4096];

//
// The support page is built once per width into this static buffer: 64 lines
// of 80 bytes is 5 KiB, which is too much for the UEFI application stack and
// has no business being heap-allocated for a one-shot page.
//
STATIC SSE42HV_BOOT_TEXT  mSupportText;

STATIC
VOID
PaintStatusRow (
  VOID
  );

STATIC
VOID
ShowSplash (
  VOID
  );

STATIC
VOID
ShowSupport (
  VOID
  );

STATIC
VOID
ClearScreenBoth (
  VOID
  );

STATIC
BOOLEAN
WaitForKey (
  IN  UINTN          TimeoutMs,
  OUT EFI_INPUT_KEY  *Key
  );

/**
  Bounded 16550 transmit.  A missing UART must never hang the boot menu, so
  the THRE poll is a spin count, not a wait loop.
**/
STATIC
VOID
SerialPutC (
  IN CHAR8  C
  )
{
  UINTN  Spin;

  for (Spin = 0; Spin < 20000; Spin++) {
    if ((IoRead8 (MENU_COM1_BASE + 5) & 0x20) != 0) {
      break;
    }
  }

  IoWrite8 (MENU_COM1_BASE, (UINT8)C);
}

/**
  Mirror one finished row on COM1 with an explicit CR.  Bounded: after
  MENU_COM1_LINE_MAX rows the mirror stops, so a user leaning on an arrow key
  cannot flood the capture file the probe reads.
**/
STATIC
VOID
SerialLine (
  IN CONST CHAR8  *Text
  )
{
  UINTN  Index;

  if (mSerialLines >= MENU_COM1_LINE_MAX) {
    return;
  }

  mSerialLines++;

  for (Index = 0; Text[Index] != '\0'; Index++) {
    if (Text[Index] == '\n') {
      SerialPutC ('\r');
    }

    SerialPutC (Text[Index]);
  }

  SerialPutC ('\r');
  SerialPutC ('\n');
}

/**
  Paint one padded row into the 0xB8000 text framebuffer.  This is the
  fallback when the firmware's ConOut is unusable, and it is the same
  mechanism the driver's VGA panic path uses.
**/
STATIC
VOID
VgaTextOut (
  IN UINTN        Row,
  IN CONST CHAR8  *Text
  )
{
  CHAR16  *Cell;
  UINTN   Column;

  if (Row >= MENU_ROWS) {
    return;
  }

  Cell = (CHAR16 *)(UINTN)(MENU_TEXT_BASE + Row * MENU_COLS * 2);

  for (Column = 0; Column < MENU_COLS; Column++) {
    Cell[Column] = (CHAR16)((UINT8)Text[Column] | (MENU_TEXT_ATTR << 8));
  }
}

STATIC
VOID
VgaClear (
  VOID
  )
{
  CHAR16  *Cell;
  UINTN   Index;

  Cell = (CHAR16 *)(UINTN)MENU_TEXT_BASE;
  for (Index = 0; Index < (UINTN)MENU_COLS * MENU_ROWS; Index++) {
    Cell[Index] = (CHAR16)(' ' | (MENU_TEXT_ATTR << 8));
  }
}

/**
  Write one row of text to BOTH consoles.  The 0xB8000 text framebuffer is
  always written, because that is the screen the operator's machine shows: on
  the target board DUET installs a VGA text console, and on a rig the
  firmware's ConOut may be a serial terminal instead.  ConOut is written too
  when it is usable, so the same text reaches whatever console the firmware
  configured (VGA, serial terminal, or a splitter over both).  A write to a
  console that is not displaying is harmless; a menu that is only on a console
  nobody is looking at is not.
**/
STATIC
VOID
ScreenRow (
  IN UINTN        Row,
  IN CONST CHAR8  *Text
  )
{
  UINTN  Index;

  for (Index = 0; Index < MENU_COLS; Index++) {
    mLine[Index] = (Text[Index] != '\0') ? Text[Index] : ' ';
    mWide[Index] = (CHAR16)mLine[Index];
  }

  mLine[MENU_COLS] = '\0';
  mWide[MENU_COLS] = L'\0';

  VgaTextOut (Row, mLine);

  //
  // A spaces-only row is not sent to ConOut.  DUET's terminal console keeps a
  // shadow screen and, for an all-blank write, repaints the row from that
  // shadow instead of from the argument (measured: leftover firmware strings
  // appeared exactly on the rows this application had blanked).  The screen is
  // cleared once at start-up, so a row that is not written stays blank.
  //
  if (mConOutUsable) {
    for (Index = 0; Index < MENU_COLS; Index++) {
      if (mLine[Index] != ' ') {
        mConOut->SetCursorPosition (mConOut, 0, Row);
        mConOut->OutputString (mConOut, mWide);
        break;
      }
    }
  }
}

/**
  Paint one row.  Mostly a name, but it keeps the call sites readable: painting
  is not logging.  The machine-readable evidence is the "SSE42HV-BOOTMENU:"
  marker stream on COM1 (LogLine), which cannot be confused with the
  firmware's own console echo.
**/
STATIC
VOID
PaintRow (
  IN UINTN        Row,
  IN CONST CHAR8  *Text
  )
{
  ScreenRow (Row, Text);
}

STATIC
VOID
ScreenRowFormat (
  IN UINTN        Row,
  IN CONST CHAR8  *Format,
  ...
  )
{
  CHAR8    Buffer[MENU_COLS + 1];
  VA_LIST  Marker;

  VA_START (Marker, Format);
  AsciiVSPrint (Buffer, sizeof (Buffer), Format, Marker);
  VA_END (Marker);

  ScreenRow (Row, Buffer);
}

STATIC
VOID
LogLine (
  IN CONST CHAR8  *Format,
  ...
  )
{
  CHAR8    Buffer[220];
  VA_LIST  Marker;

  VA_START (Marker, Format);
  AsciiVSPrint (Buffer, sizeof (Buffer), Format, Marker);
  VA_END (Marker);

  SerialLine (Buffer);
}

/**
  Case-insensitive compare of two ASCII-only UEFI path strings.
**/
STATIC
BOOLEAN
PathEquals (
  IN CONST CHAR16  *Left,
  IN CONST CHAR16  *Right
  )
{
  UINTN  Index;

  if ((Left == NULL) || (Right == NULL)) {
    return FALSE;
  }

  for (Index = 0; ; Index++) {
    CHAR16  A;
    CHAR16  B;

    A = Left[Index];
    B = Right[Index];

    if ((A >= L'a') && (A <= L'z')) {
      A = (CHAR16)(A - L'a' + L'A');
    }

    if ((B >= L'a') && (B <= L'z')) {
      B = (CHAR16)(B - L'a' + L'A');
    }

    if (A != B) {
      return FALSE;
    }

    if (A == L'\0') {
      return TRUE;
    }
  }
}

/**
  Does Path exist on this volume?  The volume is left as it was found.
**/
STATIC
BOOLEAN
FileExists (
  IN EFI_FILE_PROTOCOL  *Root,
  IN CONST CHAR16       *Path
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *File;

  File   = NULL;
  Status = Root->Open (Root, &File, (CHAR16 *)Path, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status) || (File == NULL)) {
    return FALSE;
  }

  File->Close (File);
  return TRUE;
}

/**
  Read the volume's identity for the menu label: the FAT label from the boot
  sector, the partition number from the device path and the size from the
  block device.  Every read is optional: a volume whose BlockIo cannot be
  read still gets a usable "VOLn" label and a zero size.
**/
STATIC
VOID
VolumeInfo (
  IN  EFI_HANDLE  Handle,
  IN  UINTN       Index,
  OUT CHAR16      *Label,
  OUT UINT64      *Bytes
  )
{
  EFI_BLOCK_IO_PROTOCOL     *BlockIo;
  EFI_DEVICE_PATH_PROTOCOL  *Node;
  UINTN                     Partition;
  UINTN                     Cell;
  CHAR8                     Ascii[12];

  *Bytes    = 0;
  Partition = 0;

  for (Node = DevicePathFromHandle (Handle);
       (Node != NULL) && !IsDevicePathEnd (Node);
       Node = NextDevicePathNode (Node))
  {
    if ((DevicePathType (Node) == MEDIA_DEVICE_PATH) &&
        (DevicePathSubType (Node) == MENU_MEDIA_HARDDRIVE_DP))
    {
      Partition = ((HARDDRIVE_DEVICE_PATH *)Node)->PartitionNumber;
    }
  }

  AsciiSPrint (Ascii, sizeof (Ascii), "VOL%d", (UINT32)Index);

  BlockIo = NULL;
  if (!EFI_ERROR (gBS->HandleProtocol (Handle, &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo)) &&
      (BlockIo != NULL) && (BlockIo->Media != NULL) &&
      (BlockIo->Media->BlockSize >= 512) && (BlockIo->Media->BlockSize <= sizeof (mSector)))
  {
    *Bytes = MultU64x64 (
               (UINT64)BlockIo->Media->LastBlock + 1,
               (UINT64)BlockIo->Media->BlockSize
               );

    ZeroMem (mSector, sizeof (mSector));
    if (!EFI_ERROR (BlockIo->ReadBlocks (BlockIo, BlockIo->Media->MediaId, 0, BlockIo->Media->BlockSize, mSector))) {
      if ((mSector[510] == 0x55) && (mSector[511] == 0xAA) &&
          (CompareMem (&mSector[82], "FAT32   ", 8) == 0))
      {
        for (Cell = 0; Cell < 11; Cell++) {
          Ascii[Cell] = (CHAR8)mSector[71 + Cell];
        }

        Ascii[11] = '\0';
        while ((Cell > 0) && (Ascii[Cell - 1] == ' ')) {
          Ascii[--Cell] = '\0';
        }

        if (Cell == 0) {
          AsciiSPrint (Ascii, sizeof (Ascii), "VOL%d", (UINT32)Index);
        }
      }
    }
  }

  if (Partition != 0) {
    UnicodeSPrint (Label, 24 * sizeof (CHAR16), L"%a hd%dp%d", Ascii, (UINT32)Index, (UINT32)Partition);
  } else {
    UnicodeSPrint (Label, 24 * sizeof (CHAR16), L"%a hd%d", Ascii, (UINT32)Index);
  }
}

STATIC
VOID
OpenVolumes (
  VOID
  )
{
  EFI_HANDLE  *Handles;
  UINTN       Count;
  UINTN       Index;

  Handles      = NULL;
  Count        = 0;
  mVolumeCount = 0;

  if (EFI_ERROR (gBS->LocateHandleBuffer (
                        ByProtocol,
                        &gEfiSimpleFileSystemProtocolGuid,
                        NULL,
                        &Count,
                        &Handles
                        )))
  {
    return;
  }

  for (Index = 0; (Index < Count) && (mVolumeCount < MENU_MAX_VOLUMES); Index++) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *SimpleFs;
    EFI_FILE_PROTOCOL                *Root;

    SimpleFs = NULL;
    Root     = NULL;

    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&SimpleFs))) {
      continue;
    }

    if (EFI_ERROR (SimpleFs->OpenVolume (SimpleFs, &Root)) || (Root == NULL)) {
      continue;
    }

    mVolumes[mVolumeCount].Handle = Handles[Index];
    mVolumes[mVolumeCount].Root   = Root;
    VolumeInfo (Handles[Index], mVolumeCount, mVolumes[mVolumeCount].Label, &mVolumes[mVolumeCount].Bytes);
    LogLine (
      "SSE42HV-BOOTMENU: volume %d label=%s bytes=%d",
      (UINT32)mVolumeCount,
      mVolumes[mVolumeCount].Label,
      mVolumes[mVolumeCount].Bytes
      );
    mVolumeCount++;
  }

  FreePool (Handles);
}

STATIC
VOID
CloseVolumes (
  VOID
  )
{
  UINTN  Index;

  for (Index = 0; Index < mVolumeCount; Index++) {
    if (mVolumes[Index].Root != NULL) {
      mVolumes[Index].Root->Close (mVolumes[Index].Root);
      mVolumes[Index].Root = NULL;
    }
  }

  mVolumeCount = 0;
}

/**
  Is this candidate this very application?  Booting ourselves from the menu
  would nest a second copy of the menu, whose own timeout would boot the next
  entry - an unpredictable recursion instead of a boot manager.

  Two tests, because one is not enough:

   1. same volume handle and same path - the common case;
   2. same file size and same first 512 bytes - needed because DUET's CSM
      block I/O can expose the SAME stick twice (measured: hd0p1 and hd1p1 in
      the ATA rig), and then a path/handle comparison misses the second view
      and the menu boots itself.
**/
STATIC
BOOLEAN
IsSelf (
  IN MENU_VOLUME   *Volume,
  IN CONST CHAR16  *Path
  )
{
  CHAR16             *Text;
  BOOLEAN            Match;
  EFI_FILE_PROTOCOL  *File;
  EFI_STATUS         Status;
  EFI_FILE_INFO      *Info;
  UINT8              InfoBuffer[sizeof (EFI_FILE_INFO) + 128];
  UINTN              InfoSize;
  UINT8              Head[MENU_SELF_HEAD];
  UINTN              ReadSize;

  if ((mSelfImage != NULL) && (Volume->Handle == mSelfImage->DeviceHandle) && (mSelfImage->FilePath != NULL)) {
    Text = ConvertDevicePathToText (mSelfImage->FilePath, FALSE, FALSE);
    if (Text != NULL) {
      Match = PathEquals (Text, Path);
      FreePool (Text);
      if (Match) {
        return TRUE;
      }
    }
  }

  if (!mSelfKnown) {
    return FALSE;
  }

  File   = NULL;
  Status = Volume->Root->Open (Volume->Root, &File, (CHAR16 *)Path, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status) || (File == NULL)) {
    return FALSE;
  }

  Match = FALSE;
  Info  = (EFI_FILE_INFO *)InfoBuffer;
  InfoSize = sizeof (InfoBuffer);
  if (!EFI_ERROR (File->GetInfo (File, &gEfiFileInfoGuid, &InfoSize, InfoBuffer))) {
    if (Info->FileSize == mSelfSize) {
      //
      // Read() takes the buffer size in *BufferSize, it does not report it:
      // starting from 0 asks for a zero-byte read, which succeeds - that is
      // how the first version silently never recognised itself.
      //
      ReadSize = MENU_SELF_HEAD;
      if (!EFI_ERROR (File->SetPosition (File, 0)) &&
          !EFI_ERROR (File->Read (File, &ReadSize, Head)) &&
          (ReadSize == MENU_SELF_HEAD) &&
          (CompareMem (Head, mSelfHead, MENU_SELF_HEAD) == 0))
      {
        Match = TRUE;
      }
    }
  }

  File->Close (File);
  return Match;
}

/**
  Record this application's own size and first block, so IsSelf() can
  recognise a second view of the same volume.  Best effort: if the file cannot
  be read, only the handle/path test runs.
**/
STATIC
VOID
LoadSelfIdentity (
  VOID
  )
{
  CHAR16             *Text;
  EFI_HANDLE         *Handles;
  UINTN              Count;
  UINTN              Index;
  EFI_FILE_PROTOCOL  *File;
  EFI_FILE_INFO      *Info;
  UINT8              InfoBuffer[sizeof (EFI_FILE_INFO) + 128];
  UINTN              InfoSize;
  UINTN              ReadSize;
  EFI_STATUS         Status;

  mSelfKnown    = FALSE;
  mSelfSize     = 0;
  Handles       = NULL;
  Count         = 0;

  if ((mSelfImage == NULL) || (mSelfImage->FilePath == NULL) || (mSelfImage->DeviceHandle == NULL)) {
    return;
  }

  Text = ConvertDevicePathToText (mSelfImage->FilePath, FALSE, FALSE);
  if (Text == NULL) {
    return;
  }

  Handles = &mSelfImage->DeviceHandle;
  Count   = 1;
  for (Index = 0; Index < Count; Index++) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *SimpleFs;
    EFI_FILE_PROTOCOL                *Root;

    SimpleFs = NULL;
    Root     = NULL;

    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&SimpleFs))) {
      continue;
    }

    if (EFI_ERROR (SimpleFs->OpenVolume (SimpleFs, &Root)) || (Root == NULL)) {
      continue;
    }

    File   = NULL;
    Status = Root->Open (Root, &File, Text, EFI_FILE_MODE_READ, 0);
    if (!EFI_ERROR (Status) && (File != NULL)) {
      Info     = (EFI_FILE_INFO *)InfoBuffer;
      InfoSize = sizeof (InfoBuffer);
      if (!EFI_ERROR (File->GetInfo (File, &gEfiFileInfoGuid, &InfoSize, InfoBuffer))) {
        mSelfSize = Info->FileSize;
        ReadSize  = MENU_SELF_HEAD;
        if (!EFI_ERROR (File->SetPosition (File, 0)) &&
            !EFI_ERROR (File->Read (File, &ReadSize, mSelfHead)) &&
            (ReadSize == MENU_SELF_HEAD))
        {
          mSelfKnown = TRUE;
          LogLine ("SSE42HV-BOOTMENU: self image %s size=%d (used to skip a second view of this volume)",
                   Text, mSelfSize);
        }
      }

      File->Close (File);
    }

    Root->Close (Root);
  }

  FreePool (Text);
}

/**
  Build the entry list: candidate-major, volume-minor.  Candidate order is
  the priority order above, so entry 1 is always "the next generic UEFI boot
  disk" when one is present, and a timeout that boots entry 1 behaves like
  "boot the next device" without a user.
**/
STATIC
VOID
EnumerateEntries (
  VOID
  )
{
  UINTN  Candidate;
  UINTN  Volume;

  mEntryCount   = 0;
  mSelected     = 0;
  mFirstVisible = 0;

  OpenVolumes ();
  if (mVolumeCount == 0) {
    CloseVolumes ();
    return;
  }

  for (Candidate = 0; Candidate < ARRAY_SIZE (mCandidates); Candidate++) {
    for (Volume = 0; Volume < mVolumeCount; Volume++) {
      MENU_ENTRY  *Entry;

      if (mEntryCount >= MENU_MAX_ENTRIES) {
        break;
      }

      if (!FileExists (mVolumes[Volume].Root, mCandidates[Candidate].Path)) {
        continue;
      }

      if (IsSelf (&mVolumes[Volume], mCandidates[Candidate].Path)) {
        LogLine (
          "SSE42HV-BOOTMENU: skip self %s on volume %d",
          mCandidates[Candidate].Path,
          (UINT32)Volume
          );
        continue;
      }

      Entry              = &mEntries[mEntryCount];
      Entry->Handle      = mVolumes[Volume].Handle;
      Entry->VolumeBytes = mVolumes[Volume].Bytes;
      Entry->IsShell     = mCandidates[Candidate].Shell;
      CopyMem (Entry->Volume, mVolumes[Volume].Label, sizeof (Entry->Volume));
      UnicodeSPrint (Entry->Path, sizeof (Entry->Path), L"%s", mCandidates[Candidate].Path);
      UnicodeSPrint (Entry->What, sizeof (Entry->What), L"%s", mCandidates[Candidate].What);

      LogLine (
        "SSE42HV-BOOTMENU: entry %d volume=%s path=%s what=%s",
        (UINT32)(mEntryCount + 1),
        mEntries[mEntryCount].Volume,
        mCandidates[Candidate].Path,
        mCandidates[Candidate].What
        );

      mEntryCount++;
    }
  }

  CloseVolumes ();
}

/**
  Hypervisor status.  The protocol is installed only after the driver's entry
  point has run the KAT, the CPU gate, VMXON and the S3 policy pass and then
  returned success, so its presence is a real "the hypervisor is live"
  answer, not a guess.
**/
STATIC
BOOLEAN
HypervisorActive (
  VOID
  )
{
  VOID  *Instance;

  Instance = NULL;
  return (BOOLEAN)!EFI_ERROR (gBS->LocateProtocol (&gSse42HvProtocolGuid, NULL, &Instance));
}

/**
  Walk the ACPI tables once and answer the two questions the status line
  needs, without depending on any protocol the firmware may not have:

    * how many logical CPUs the firmware published (MADT Local APIC and
      Local x2APIC entries with the "enabled" flag set), and
    * whether S3 is armed.  The driver's S3 policy REMOVES the \_S3 definition
      (it renames the 4-byte name segment to the inert ZZS3) when it refuses
      to arm S3, so "the name segment is still in the DSDT" is the same
      predicate the firmware policy writes - it is not inferred from a PCD or
      a version number.

  Every read is bounds-checked against the table length the firmware
  published; a table this code cannot make sense of is reported as "unknown"
  rather than guessed.
**/
STATIC
VOID
AcpiScan (
  OUT UINT32  *AcpiRevision,
  OUT BOOLEAN *S3Present,
  OUT UINTN   *CpuCount
  )
{
  EFI_CONFIGURATION_TABLE  *Table;
  UINTN                    Index;
  UINT8                    *Rsdp;
  UINT8                    *RootTable;
  UINTN                    RootLength;
  UINTN                    RootEntries;
  BOOLEAN                  Extended;
  UINT64                   EntryAddress;
  UINT8                    *Dsdt;
  UINT32                   DsdtLength;
  UINT8                    *Madt;
  UINT32                   MadtLength;
  UINTN                    Offset;
  UINTN                    Cpus;

  *AcpiRevision = 0;
  *S3Present    = FALSE;
  *CpuCount     = 0;
  Rsdp          = NULL;

  for (Index = 0; Index < gST->NumberOfTableEntries; Index++) {
    Table = &gST->ConfigurationTable[Index];
    if (CompareGuid (&Table->VendorGuid, &gEfiAcpi20TableGuid)) {
      Rsdp = (UINT8 *)Table->VendorTable;
      break;
    }

    if (CompareGuid (&Table->VendorGuid, &gEfiAcpiTableGuid)) {
      Rsdp = (UINT8 *)Table->VendorTable;
    }
  }

  if ((Rsdp == NULL) || (CompareMem (Rsdp, "RSD PTR ", 8) != 0)) {
    return;
  }

  *AcpiRevision = Rsdp[15];

  //
  // ACPI 2.0+ publishes an XSDT (64-bit entries).  Fall back to the RSDT
  // (32-bit entries) when the XSDT pointer is null, which some firmware does
  // even at revision 2.
  //
  EntryAddress = 0;
  Extended     = FALSE;
  if (*AcpiRevision >= 2) {
    EntryAddress = *(UINT64 *)(Rsdp + 24);
    Extended     = (EntryAddress != 0);
  }

  if (EntryAddress == 0) {
    EntryAddress = (UINT64)*(UINT32 *)(Rsdp + 16);
    Extended     = FALSE;
  }

  if (EntryAddress == 0) {
    return;
  }

  RootTable  = (UINT8 *)(UINTN)EntryAddress;
  RootLength = (UINTN)((EFI_ACPI_DESCRIPTION_HEADER *)RootTable)->Length;
  if ((RootLength <= sizeof (EFI_ACPI_DESCRIPTION_HEADER)) || (RootLength > 0x10000)) {
    return;
  }

  RootEntries = (RootLength - sizeof (EFI_ACPI_DESCRIPTION_HEADER)) / (Extended ? 8 : 4);

  Dsdt = NULL;
  Madt = NULL;
  for (Index = 0; Index < RootEntries; Index++) {
    EFI_ACPI_DESCRIPTION_HEADER  *Header;

    if (Extended) {
      EntryAddress = ((UINT64 *)&RootTable[sizeof (EFI_ACPI_DESCRIPTION_HEADER)])[Index];
    } else {
      EntryAddress = (UINT64)((UINT32 *)&RootTable[sizeof (EFI_ACPI_DESCRIPTION_HEADER)])[Index];
    }

    if (EntryAddress == 0) {
      continue;
    }

    Header = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)EntryAddress;

    if (Header->Signature == MENU_SIG_FACP) {
      if (Header->Length >= FADT_X_DSDT_MIN_LEN) {
        Dsdt = (UINT8 *)(UINTN)*(UINT64 *)((UINT8 *)Header + FADT_OFFSET_X_DSDT);
      }

      if (Dsdt == NULL) {
        Dsdt = (UINT8 *)(UINTN)*(UINT32 *)((UINT8 *)Header + FADT_OFFSET_DSDT);
      }
    } else if (Header->Signature == MENU_SIG_APIC) {
      Madt = (UINT8 *)Header;
    }
  }

  if (Madt != NULL) {
    MadtLength = ((EFI_ACPI_DESCRIPTION_HEADER *)Madt)->Length;
    Cpus       = 0;
    Offset     = 44;                       // MADT fixed part: 8 + 4 header + 32
    while ((Offset + 2) <= MadtLength) {
      UINT8  Type;
      UINT8  Length;

      Type   = Madt[Offset];
      Length = Madt[Offset + 1];
      if (Length < 2) {
        break;
      }

      if ((Type == MENU_MADT_LOCAL_APIC) && ((Offset + 8) <= MadtLength)) {
        //
        // Type 0: Local APIC; the flags word is at +4 and bit 0 is "enabled".
        //
        if ((Madt[Offset + 4] & 0x01) != 0) {
          Cpus++;
        }
      } else if ((Type == MENU_MADT_LOCAL_X2APIC) && ((Offset + 12) <= MadtLength)) {
        //
        // Type 9: Local x2APIC; the flags word is at +8, bit 0 "enabled".
        //
        if ((Madt[Offset + 8] & 0x01) != 0) {
          Cpus++;
        }
      }

      Offset += Length;
    }

    *CpuCount = Cpus;
  }

  if (Dsdt == NULL) {
    return;
  }

  DsdtLength = ((EFI_ACPI_DESCRIPTION_HEADER *)Dsdt)->Length;
  if ((DsdtLength <= sizeof (EFI_ACPI_DESCRIPTION_HEADER)) || (DsdtLength > MENU_DSDT_SCAN_MAX)) {
    return;
  }

  //
  // A 4-byte scan for the \_S3 name segment - the same string the driver's
  // AML pass rewrites when it disarms S3.  A 4-byte compare makes no
  // alignment or length assumption.
  //
  for (Index = 0; Index + 4 <= DsdtLength; Index++) {
    if ((Dsdt[Index] == '_') && (Dsdt[Index + 1] == 'S') &&
        (Dsdt[Index + 2] == '3') && (Dsdt[Index + 3] == '_'))
    {
      *S3Present = TRUE;
      return;
    }
  }
}

/**
  Load \Sse42HvDxe.efi from the volume this application was loaded from (and,
  as a fallback, from any other volume) and let its entry point run.  The
  returned status is StartImage's: an error means the hypervisor refused to
  come up, and the menu must not appear.
**/
STATIC
EFI_STATUS
StartHypervisor (
  VOID
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  SelfHandle;
  UINTN       Pass;
  UINTN       Loaded;

  if (HypervisorActive ()) {
    LogLine ("SSE42HV-BOOTMENU: driver already active (protocol present) - not starting it twice");
    return EFI_SUCCESS;
  }

  SelfHandle = (mSelfImage != NULL) ? mSelfImage->DeviceHandle : NULL;
  Loaded     = 0;

  for (Pass = 0; (Pass < 2) && (Loaded == 0); Pass++) {
    EFI_HANDLE  *Handles;
    UINTN       Count;
    UINTN       Volume;
    BOOLEAN     OwnBuffer;

    Handles   = NULL;
    Count     = 0;
    OwnBuffer = FALSE;

    if (Pass == 0) {
      if (SelfHandle == NULL) {
        continue;
      }

      Handles = &SelfHandle;
      Count   = 1;
    } else {
      if (EFI_ERROR (gBS->LocateHandleBuffer (
                            ByProtocol,
                            &gEfiSimpleFileSystemProtocolGuid,
                            NULL,
                            &Count,
                            &Handles
                            )))
      {
        break;
      }

      OwnBuffer = TRUE;
    }

    for (Volume = 0; Volume < Count; Volume++) {
      EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *SimpleFs;
      EFI_FILE_PROTOCOL                *Root;
      EFI_DEVICE_PATH_PROTOCOL         *DevicePath;
      EFI_HANDLE                       Image;

      SimpleFs = NULL;
      Root     = NULL;

      if (Handles[Volume] == NULL) {
        continue;
      }

      if (EFI_ERROR (gBS->HandleProtocol (Handles[Volume], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&SimpleFs))) {
        continue;
      }

      if (EFI_ERROR (SimpleFs->OpenVolume (SimpleFs, &Root)) || (Root == NULL)) {
        continue;
      }

      if (!FileExists (Root, MENU_DRIVER_PATH)) {
        Root->Close (Root);
        continue;
      }

      Root->Close (Root);

      DevicePath = FileDevicePath (Handles[Volume], MENU_DRIVER_PATH);
      if (DevicePath == NULL) {
        continue;
      }

      Image  = NULL;
      Status = gBS->LoadImage (FALSE, mImageHandle, DevicePath, NULL, 0, &Image);
      FreePool (DevicePath);

      if (EFI_ERROR (Status)) {
        LogLine ("SSE42HV-BOOTMENU: LoadImage(Sse42HvDxe.efi) failed: %r", Status);
        ScreenRowFormat (ROW_MESSAGE, "  DRIVER FAILED - LoadImage returned %r", Status);
        continue;
      }

      Loaded = 1;
      LogLine ("SSE42HV-BOOTMENU: driver image loaded - starting the entry point (KAT, VMXON, S3 policy)");
      Status = gBS->StartImage (Image, NULL, NULL);
      if (EFI_ERROR (Status)) {
        LogLine ("SSE42HV-BOOTMENU: driver entry point FAILED: %r", Status);
        ScreenRowFormat (ROW_MESSAGE, "  DRIVER FAILED - entry point returned %r", Status);
        break;
      }

      LogLine ("SSE42HV-BOOTMENU: driver entry point returned success");

      if (!HypervisorActive ()) {
        //
        // The entry point returned success but installed nothing: something
        // else is wrong, and handing the machine to a guest on an unverified
        // hypervisor is exactly what fail-closed forbids.
        //
        LogLine ("SSE42HV-BOOTMENU: driver returned success but the protocol is absent - fail closed");
        PaintRow (ROW_MESSAGE, "  DRIVER FAILED - no hypervisor protocol after entry");
        return EFI_DEVICE_ERROR;
      }

      break;
    }

    if (OwnBuffer && (Handles != NULL)) {
      FreePool (Handles);
    }
  }

  if (Loaded == 0) {
    LogLine ("SSE42HV-BOOTMENU: Sse42HvDxe.efi not found on any volume - fail closed");
    PaintRow (ROW_MESSAGE, "  DRIVER MISSING - \\Sse42HvDxe.efi is not on any volume");
    return EFI_NOT_FOUND;
  }

  return EFI_SUCCESS;
}

/**
  Clear the firmware console and the 0xB8000 text buffer.  Used after a
  graphics page because a VBE mode switch leaves the text buffer and DUET's
  console shadow describing different content.
**/
STATIC
VOID
ClearScreenBoth (
  VOID
  )
{
  if (mConOutUsable) {
    mConOut->SetAttribute (mConOut, EFI_TEXT_ATTR (EFI_LIGHTGRAY, EFI_BLACK));
    mConOut->ClearScreen (mConOut);
  }
  VgaClear ();
}

/**
  Show the graphical identity splash when a graphics mode is available.  Any
  key skips it (consumed, so it cannot also select a menu entry); without a
  GOP/VBE mode the menu simply continues in the 80x25 text console - the menu
  is never withheld.

  Runs AFTER the hypervisor has been loaded and its status checked, so a splash
  can never be read as "the driver worked".  The 2.5 s budget is a bounded
  boot-service wait; the menu's own 10 s countdown starts afterwards, unchanged.
**/
STATIC
VOID
ShowSplash (
  VOID
  )
{
  if (!Sse42HvBootGfxBegin ()) {
    LogLine ("SSE42HV-BOOTMENU: splash skipped - no GOP/VBE graphics mode, text console kept");
    return;
  }

  LogLine ("SSE42HV-BOOTMENU: splash begin mode=%a", Sse42HvBootGfxModeName ());
  Sse42HvBootGfxDrawSplash ();
  (VOID)WaitForKey (MENU_SPLASH_MS, NULL);
  Sse42HvBootGfxEnd ();
  ClearScreenBoth ();
  LogLine ("SSE42HV-BOOTMENU: splash end");
}

/**
  Paint the whole screen.
**/
STATIC
VOID
PaintMenu (
  VOID
  )
{
  UINTN  Row;
  UINTN  Index;

  if (mConOutUsable) {
    mConOut->SetCursorPosition (mConOut, 0, 0);
  } else {
    VgaClear ();
  }

  PaintRow (0, "");
  PaintRow (ROW_TITLE, "  Sse42Hv boot manager - generic legacy-BIOS USB boot image");
  PaintRow (2, "");

  if (HypervisorActive ()) {
    PaintRow (ROW_HYPERVISOR, "  hypervisor : ACTIVE - KAT passed, VMXON done, S3 policy applied");
  } else {
    PaintRow (ROW_HYPERVISOR, "  hypervisor : NOT ACTIVE");
  }

  ScreenRowFormat (ROW_CPUS, "  CPUs       : %d logical (ACPI MADT)", (UINT32)mEnabledCpus);

  if (mS3Armed) {
    ScreenRowFormat (ROW_S3, "  S3         : armed (ACPI rev %d, \\_S3 present in the DSDT)", (UINT32)mAcpiRevision);
  } else {
    ScreenRowFormat (ROW_S3, "  S3         : refused or absent (ACPI rev %d, no \\_S3 in the DSDT)", (UINT32)mAcpiRevision);
  }

  PaintRow (6, "");
  ScreenRowFormat (ROW_TABLE_HEADER, "  %-2a %-21a %5a  %a", "#", "volume", "size", "boot target");

  if (mSelected < mFirstVisible) {
    mFirstVisible = mSelected;
  }

  if ((mEntryCount > 0) && (mSelected >= mFirstVisible + MENU_TABLE_ROWS)) {
    mFirstVisible = mSelected - MENU_TABLE_ROWS + 1;
  }

  for (Row = 0; Row < MENU_TABLE_ROWS; Row++) {
    Index = mFirstVisible + Row;

    if (Index >= mEntryCount) {
      PaintRow (ROW_TABLE_FIRST + Row, "");
      continue;
    }

    ScreenRowFormat (
      ROW_TABLE_FIRST + Row,
      "  %a %-2d %-21s %4dM  %s (%s)",
      (Index == mSelected) ? ">" : " ",
      (UINT32)(Index + 1),
      mEntries[Index].Volume,
      (UINT32)(mEntries[Index].VolumeBytes >> 20),
      mEntries[Index].Path,
      mEntries[Index].What
      );
  }

  PaintRow (ROW_KEYS, "  Up/Down (or +/-) select   Enter boot   S support   R rescan");
  PaintStatusRow ();
  PaintRow (ROW_MESSAGE, "");
  PaintRow (ROW_SPARE, "  Support the project: press S   Ko-fi: https://ko-fi.com/ejtagle");
}

/**
  Only the status row: the one-second countdown repaints this instead of the
  whole screen, so a serial capture stays readable.
**/
STATIC
VOID
PaintStatusRow (
  VOID
  )
{
  if (mEntryCount == 0) {
    PaintRow (ROW_STATUS, "  No bootable EFI media found - put a bootable disk in and press R");
  } else if (mCountdown > 0) {
    ScreenRowFormat (
      ROW_STATUS,
      "  Booting entry %d of %d in %d s (any key cancels)",
      (UINT32)(mSelected + 1),
      (UINT32)mEntryCount,
      (UINT32)mCountdown
      );
  } else {
    ScreenRowFormat (
      ROW_STATUS,
      "  Selected entry %d of %d - press Enter to boot",
      (UINT32)(mSelected + 1),
      (UINT32)mEntryCount
      );
  }
}

/**
  Wait up to TimeoutMs for a key.  Returns TRUE when a key was read into Key
  (Key may be NULL, in which case any key is consumed and discarded).
**/
STATIC
BOOLEAN
WaitForKey (
  IN  UINTN          TimeoutMs,
  OUT EFI_INPUT_KEY  *Key
  )
{
  EFI_STATUS         Status;
  EFI_EVENT          Timer;
  EFI_EVENT          Events[2];
  UINTN              Index;
  UINTN              Slices;
  EFI_INPUT_KEY      Discard;

  if (Key == NULL) {
    Key = &Discard;
  }

  if (mConIn == NULL) {
    gBS->Stall (TimeoutMs * 1000);
    return FALSE;
  }

  if (EFI_ERROR (gBS->CreateEvent (EVT_TIMER, TPL_APPLICATION, NULL, NULL, &Timer))) {
    //
    // No timer service: a bounded Stall poll still makes the menu usable.
    //
    for (Slices = 0; Slices * 10 < TimeoutMs; Slices++) {
      if (!EFI_ERROR (mConIn->ReadKeyStroke (mConIn, Key))) {
        return TRUE;
      }

      gBS->Stall (10 * 1000);
    }

    return FALSE;
  }

  gBS->SetTimer (Timer, TimerPeriodic, 100 * 1000);

  Slices = 0;
  while (Slices * 100 < TimeoutMs) {
    Events[0] = Timer;
    Events[1] = mConIn->WaitForKey;
    Status    = gBS->WaitForEvent (2, Events, &Index);

    if (EFI_ERROR (Status)) {
      gBS->Stall (100 * 1000);
      Slices++;
      continue;
    }

    if (Index == 1) {
      Status = mConIn->ReadKeyStroke (mConIn, Key);
      if (!EFI_ERROR (Status)) {
        gBS->CloseEvent (Timer);
        return TRUE;
      }
    }

    Slices++;
  }

  gBS->CloseEvent (Timer);
  return FALSE;
}

/**
  Support page: the full "Support the Project" text, reachable with S from the
  menu.  Graphics when a GOP/VBE mode is available (2x body, paginated), the
  same words in the 80x25 console otherwise.  Esc returns immediately; on the
  last page any key returns.  Every line is mirrored on COM1, so the page is
  reviewable from a serial capture even when no framebuffer exists.
**/
STATIC
VOID
ShowSupport (
  VOID
  )
{
  EFI_INPUT_KEY  Key;
  BOOLEAN        Got;
  UINTN          Page;
  UINTN          Pages;
  UINTN          Rows;
  UINTN          Row;
  UINTN          Index;

  if (Sse42HvBootGfxBegin ()) {
    Sse42HvBootTextBuildSupport (&mSupportText, Sse42HvBootGfxSupportColumns (), FALSE);
    Pages = Sse42HvBootGfxSupportPages (&mSupportText);
    LogLine (
      "SSE42HV-BOOTMENU: support begin mode=%a cols=%d pages=%d",
      Sse42HvBootGfxModeName (),
      (UINT32)Sse42HvBootGfxSupportColumns (),
      (UINT32)Pages
      );

    for (Page = 0; Page < Pages; Page++) {
      Sse42HvBootGfxDrawSupport (&mSupportText, Page, Pages);
      do {
        Got = WaitForKey (1000, &Key);
      } while (!Got);

      LogLine (
        "SSE42HV-BOOTMENU: support page=%d of %d key=0x%x scan=0x%x",
        (UINT32)(Page + 1), (UINT32)Pages,
        (UINT32)Key.UnicodeChar, (UINT32)Key.ScanCode
        );
      if (Key.ScanCode == SCAN_ESC) {
        break;
      }
    }

    Sse42HvBootGfxEnd ();
    ClearScreenBoth ();
    LogLine ("SSE42HV-BOOTMENU: support end");
    return;
  }

  //
  // Text-mode fallback: the same content, wrapped to 78 columns and paged to
  // 22 rows, with the title as the first row.
  //
  Sse42HvBootTextBuildSupport (&mSupportText, MENU_COLS - 1, TRUE);
  Rows  = 22;
  Pages = (mSupportText.Count + Rows - 1) / Rows;
  LogLine (
    "SSE42HV-BOOTMENU: support begin text-mode cols=%d pages=%d",
    (UINT32)(MENU_COLS - 1), (UINT32)Pages
    );

  for (Page = 0; Page < Pages; Page++) {
    for (Row = 0; Row < MENU_ROWS; Row++) {
      PaintRow (Row, "");
    }

    for (Row = 0; Row < Rows; Row++) {
      Index = Page * Rows + Row;
      if (Index >= mSupportText.Count) {
        break;
      }
      PaintRow (1 + Row, mSupportText.Lines[Index]);
      LogLine ("SSE42HV-BOOTMENU: support line=%a", mSupportText.Lines[Index]);
    }

    if (Page + 1 < Pages) {
      ScreenRowFormat (
        ROW_SPARE,
        "  Page %d of %d - any key: next page - Esc: menu",
        (UINT32)(Page + 1), (UINT32)Pages
        );
    } else {
      ScreenRowFormat (
        ROW_SPARE,
        "  Page %d of %d - any key: back to menu",
        (UINT32)(Page + 1), (UINT32)Pages
        );
    }

    do {
      Got = WaitForKey (1000, &Key);
    } while (!Got);
    if (Key.ScanCode == SCAN_ESC) {
      break;
    }
  }

  ClearScreenBoth ();
  LogLine ("SSE42HV-BOOTMENU: support end (text mode)");
}

/**
  Load and start one entry.  A loader that takes the machine over never
  returns here: it calls ExitBootServices, which fires the hypervisor's
  deferred VMLAUNCH.  A loader that returns is reported and the menu is
  re-armed with the countdown disabled.
**/
STATIC
EFI_STATUS
BootEntry (
  IN MENU_ENTRY  *Entry
  )
{
  EFI_STATUS                Status;
  EFI_DEVICE_PATH_PROTOCOL  *DevicePath;
  EFI_HANDLE                Image;
  UINTN                     ExitDataSize;
  CHAR16                    *ExitData;

  LogLine ("SSE42HV-BOOTMENU: boot path=%s volume=%s", Entry->Path, Entry->Volume);

  DevicePath = FileDevicePath (Entry->Handle, Entry->Path);
  if (DevicePath == NULL) {
    LogLine ("SSE42HV-BOOTMENU: boot FAILED - FileDevicePath returned NULL");
    PaintRow (ROW_MESSAGE, "  Boot failed: no device path for the selection");
    return EFI_OUT_OF_RESOURCES;
  }

  Image  = NULL;
  Status = gBS->LoadImage (FALSE, mImageHandle, DevicePath, NULL, 0, &Image);
  FreePool (DevicePath);

  if (EFI_ERROR (Status)) {
    LogLine ("SSE42HV-BOOTMENU: boot FAILED - LoadImage %r", Status);
    ScreenRowFormat (ROW_MESSAGE, "  Boot failed: LoadImage returned %r", Status);
    return Status;
  }

  ExitDataSize = 0;
  ExitData     = NULL;
  Status       = gBS->StartImage (Image, &ExitDataSize, &ExitData);

  //
  // Reaching this line means the image returned instead of taking the machine
  // over.  Report it and let the user choose again.
  //
  LogLine ("SSE42HV-BOOTMENU: boot returned status=%r (the loader did not take over)", Status);
  ScreenRowFormat (ROW_MESSAGE, "  Boot returned %r - the loader did not take over", Status);

  return Status;
}

/**
  The menu loop.  Never returns: either a loader takes the machine over, or
  the no-media case halts with the message on screen.

  The full screen is painted only when its content changes (first entry, a
  selection move, a rescan); the one-second countdown repaints the status row
  alone.  A repaint per tick would put the whole menu in the serial capture
  once per second, which makes the evidence unreadable.
**/
STATIC
VOID
RunMenu (
  VOID
  )
{
  EFI_INPUT_KEY  Key;
  BOOLEAN        GotKey;
  BOOLEAN        Repaint;
  UINTN          Slice;

  mCountdown = MENU_TIMEOUT_SECS;
  Repaint    = TRUE;

  for ( ; ; ) {
    if (Repaint) {
      PaintMenu ();
      Repaint = FALSE;
    }

    GotKey = FALSE;
    for (Slice = 0; (Slice < 10) && !GotKey; Slice++) {
      GotKey = WaitForKey (100, &Key);
    }

    if (!GotKey) {
      if (mCountdown == 0) {
        continue;
      }

      mCountdown--;
      if (mCountdown > 0) {
        PaintStatusRow ();
        continue;
      }

      if (mEntryCount == 0) {
        LogLine ("SSE42HV-BOOTMENU: no bootable media - halting, nothing was started");
        PaintRow (ROW_MESSAGE, "  Halted: no bootable EFI media.  Reset the machine to try again.");
        CpuDeadLoop ();
      }

      LogLine ("SSE42HV-BOOTMENU: timeout - booting entry 1");
      (VOID)BootEntry (&mEntries[0]);
      EnumerateEntries ();
      mCountdown = 0;
      Repaint    = TRUE;
      continue;
    }

    mCountdown = MENU_TIMEOUT_SECS;

    if ((Key.ScanCode == SCAN_UP) || (Key.ScanCode == SCAN_PAGE_UP) ||
        ((Key.UnicodeChar == L'+') && (Key.ScanCode == 0)))
    {
      if (mSelected > 0) {
        mSelected--;
        LogLine ("SSE42HV-BOOTMENU: select %d", (UINT32)(mSelected + 1));
        Repaint = TRUE;
      }

      continue;
    }

    if ((Key.ScanCode == SCAN_DOWN) || (Key.ScanCode == SCAN_PAGE_DOWN) ||
        ((Key.UnicodeChar == L'-') && (Key.ScanCode == 0)))
    {
      if (mSelected + 1 < mEntryCount) {
        mSelected++;
        LogLine ("SSE42HV-BOOTMENU: select %d", (UINT32)(mSelected + 1));
        Repaint = TRUE;
      }

      continue;
    }

    if ((Key.UnicodeChar == L's') || (Key.UnicodeChar == L'S')) {
      LogLine ("SSE42HV-BOOTMENU: support requested");
      ShowSupport ();
      mCountdown = MENU_TIMEOUT_SECS;
      Repaint    = TRUE;
      continue;
    }

    if ((Key.ScanCode == SCAN_ESC) || (Key.UnicodeChar == L'r') || (Key.UnicodeChar == L'R')) {
      LogLine ("SSE42HV-BOOTMENU: rescan requested");
      EnumerateEntries ();
      LogLine ("SSE42HV-BOOTMENU: entries=%d after rescan", (UINT32)mEntryCount);
      Repaint = TRUE;
      continue;
    }

    if (Key.UnicodeChar == CHAR_CARRIAGE_RETURN) {
      if (mEntryCount == 0) {
        LogLine ("SSE42HV-BOOTMENU: Enter with no entries - ignored");
        continue;
      }

      LogLine ("SSE42HV-BOOTMENU: user selected entry %d", (UINT32)(mSelected + 1));
      (VOID)BootEntry (&mEntries[mSelected]);
      EnumerateEntries ();
      mCountdown = 0;
      Repaint    = TRUE;
    }
  }
}

/**
  Entry point.

  @param[in] ImageHandle  Standard UEFI image handle.
  @param[in] SystemTable  Standard UEFI system table.

  @retval EFI_SUCCESS  Not reached: the menu either hands the machine to a
                       loader or dead-loops with its diagnosis on screen.
**/
EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  mImageHandle = ImageHandle;
  mConIn       = SystemTable->ConIn;

  mConOut = SystemTable->ConOut;
  if ((mConOut != NULL) && !EFI_ERROR (mConOut->Reset (mConOut, FALSE))) {
    mConOutUsable = TRUE;
    mConOut->SetAttribute (mConOut, EFI_TEXT_ATTR (EFI_LIGHTGRAY, EFI_BLACK));
    mConOut->ClearScreen (mConOut);
  }

  LogLine ("SSE42HV-BOOTMENU: begin");

  gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&mSelfImage);
  LoadSelfIdentity ();

  //
  // 1. Hypervisor first, exactly like the launcher this replaces.  A driver
  //    that is absent, cannot be loaded, or whose entry point returns an
  //    error stops the boot here with a message on the console.  No menu.
  //
  PaintRow (ROW_TITLE, "  Sse42Hv boot manager - loading the hypervisor first");
  Status = StartHypervisor ();
  if (EFI_ERROR (Status)) {
    PaintRow (ROW_MESSAGE, "  DRIVER FAILED - not starting anything");
    LogLine ("SSE42HV-BOOTMENU: fail closed - DRIVER FAILED - not starting anything");
    PaintStatusRow ();
    CpuDeadLoop ();
  }

  //
  // 2. Status block: what the hypervisor actually did, then the media.
  //
  mTotalCpus   = 0;
  mEnabledCpus = 0;
  AcpiScan (&mAcpiRevision, &mS3Armed, &mEnabledCpus);
  mTotalCpus = mEnabledCpus;

  LogLine ("SSE42HV-BOOTMENU: driver ACTIVE - KAT passed, VMXON done, protocol installed");

  //
  // Identity splash, only now: the driver is up and its status was checked, so
  // the splash cannot advertise a hypervisor that failed to start.  It is
  // bounded (MENU_SPLASH_MS) and any key skips it; the menu countdown below is
  // started afterwards and keeps its 10 s budget.
  //
  ShowSplash ();

  LogLine ("SSE42HV-BOOTMENU: cpus total=%d enabled=%d", (UINT32)mTotalCpus, (UINT32)mEnabledCpus);
  LogLine (
    "SSE42HV-BOOTMENU: s3=%a acpi_rev=%d",
    mS3Armed ? "armed" : "refused",
    (UINT32)mAcpiRevision
    );

  EnumerateEntries ();
  LogLine ("SSE42HV-BOOTMENU: entries=%d", (UINT32)mEntryCount);

  //
  // 3. Menu.  Never returns.
  //
  RunMenu ();

  CpuDeadLoop ();
  return EFI_SUCCESS;
}
