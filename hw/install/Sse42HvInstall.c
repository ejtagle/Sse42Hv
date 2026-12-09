/** @file
  Sse42Hv install / verify / repair for a GPT disk with an ESP.

  Read Sse42HvInstall.h first: it states the user story and the safety rules.
  This file is the implementation, in the order the operations happen:

    1. InstallScan()      - enumerate whole disks, parse the GPT, find the ESP,
                            read the ESP's own structures, look at the files.
                            Every read is bounds-checked; nothing is written.
    2. InstallApply()     - the destructive path: back up (first 34 sectors, the
                            ESP's boot sector, every file that will be replaced),
                            write stage 1 into bytes 0..445 of LBA 0, write
                            DUET's FAT32 boot sector into the ESP's sector 0,
                            write the four boot files, then read everything back
                            through the RAW block device and compare.
    3. InstallVerifyOnly()- the scan again, writing nothing.
    4. InstallUninstall() - restore the backed-up bytes.

  THE ONE RULE THAT MATTERS
  Bytes 446..509 of LBA 0 (the partition table) and 510..511 (0x55AA) are never
  written by this file.  The stage-1 write is a read-modify-write of sector 0
  that only replaces bytes 0..445, and the read-back compares 446..511 against
  the copy taken before the write - so a defect there is caught before the
  screen says OK, not on the next boot.

  WHAT IS NOT VERIFIED HERE, AND IS SAID SO ON SCREEN
  The scan can only see what the firmware exposes: it cannot see a BitLocker
  header that is not at the start of a basic-data partition, and it cannot see
  an ATA model string (DUET's ATA driver publishes none), so a disk is named by
  its firmware device path, size and GPT GUID instead of a model string.

  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Sse42HvInstall.h"

#include <Library/BaseLib.h>
#include <Library/DevicePathLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/DevicePath.h>
#include <Protocol/ComponentName2.h>
#include <Protocol/SimpleFileSystem.h>

#include <Guid/FileInfo.h>

#include "Sse42HvGptStage1.h"
#include "Sse42HvGptVbr.h"

//
// GPT field offsets.  Byte offsets, not packed structures: one less thing to
// get wrong, and they match the numbers in hw/install/gptstage1.asm.
//
#define GPT_SIG              "EFI PART"
#define GPT_HEADER_SIZE      92
#define GPT_OFF_MY_LBA       24
#define GPT_OFF_ENTRY_LBA    72
#define GPT_OFF_ENTRY_COUNT  80
#define GPT_OFF_ENTRY_SIZE   84
#define GPT_OFF_ENTRY_CRC    88
#define ENTRY_OFF_TYPE       0
#define ENTRY_OFF_FIRST_LBA  32
#define ENTRY_OFF_LAST_LBA   40
#define GPT_MAX_ENTRIES      128
#define GPT_ENTRY_BYTES      128
#define GPT_ENTRIES_BYTES    (GPT_MAX_ENTRIES * GPT_ENTRY_BYTES)

//
// BPB field offsets.  FAT32 uses 36..89; FAT12/16 shares 3..61.
//
#define BPB_OFF_BYTES_PER_SEC   11
#define BPB_OFF_SEC_PER_CLUS    13
#define BPB_OFF_RESERVED        14
#define BPB_OFF_NUM_FATS        16
#define BPB_OFF_FAT_SIZE_16     22
#define BPB_OFF_HIDDEN          28
#define BPB_OFF_FAT_SIZE_32     36
#define BPB_OFF_ROOT_CLUS       44
#define BPB_VBR_LBA_OFFSET      0x1FA

//
// MEDIA_DEVICE_PATH subtype of a hard-drive node.  Spelled numerically like the
// boot menu does, because the MdePkg macro has been renamed across releases
// (MEDIA_HARDDRIVE_DP / MEDIA_HARDDISK_DP); the value is fixed by the UEFI
// specification.
//
#define INSTALL_MEDIA_HARDDRIVE_DP  0x01

//
// Partition type GUIDs, in the on-disk little-endian byte order the GPT uses.
//
STATIC CONST UINT8  mEspTypeGuid[16] = {
  0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
  0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B
};
STATIC CONST UINT8  mBasicDataGuid[16] = {
  0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
  0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7
};
STATIC CONST UINT8  mLdmMetaGuid[16] = {
  0xAA, 0xC8, 0x08, 0x58, 0x8F, 0x7E, 0xE0, 0x42,
  0x85, 0xD2, 0xE1, 0xE9, 0x04, 0x34, 0xCF, 0xB3
};
STATIC CONST UINT8  mLdmDataGuid[16] = {
  0xA0, 0x60, 0x9B, 0xAF, 0x31, 0x14, 0x62, 0x4F,
  0xBC, 0x68, 0x33, 0x11, 0x71, 0x4A, 0x69, 0xAD
};

//
// The files the chain needs, in write order.  The NV store comes first because
// bs32 only loads the loader after it has seen the NV-store entry, and because
// its cluster chain is what the driver's runtime flush later walks.
//
typedef struct {
  CONST CHAR16  *Name;            // path on the ESP
  CONST CHAR16  *BackupName;      // path under \SSE42HV\backup\files
} INSTALL_FILE_SPEC;

STATIC CONST INSTALL_FILE_SPEC  mFileSpecs[] = {
  { INSTALL_NVSTORE_NAME, L"\\SSE42HV\\backup\\files\\EFIVAR.BIN" },
  { INSTALL_LOADER_NAME,  L"\\SSE42HV\\backup\\files\\EFILDR20" },
  { INSTALL_DRIVER_NAME,  L"\\SSE42HV\\backup\\files\\Sse42HvDxe.efi" },
  { INSTALL_MENU_NAME,    L"\\SSE42HV\\backup\\files\\BOOTX64.EFI" },
};

//
// Scratch.  Static, because a UEFI application's stack is small and these are
// bounded by the protocols (512-byte sectors, at most 128 GPT entries).
//
STATIC UINT8   mSector[INSTALL_SECTOR];
STATIC UINT8   mSector2[INSTALL_SECTOR];
STATIC UINT8   mEntries[GPT_ENTRIES_BYTES];
STATIC UINT8   mChunk[4096];

//
// The volume this application was loaded from: where the installer copies the
// files it installs from.  Set once by InstallSetSelfVolume().
//
STATIC EFI_HANDLE  mSelfVolume;

//
// The source files' size and digest, computed at most once per source volume.
// The stick is read-only for the whole session, so a digest cannot go stale;
// the handle key re-computes if the source volume changes (a different stick,
// or the installed disk's own ESP when the menu was booted from it).
//
typedef struct {
  EFI_HANDLE  Volume;
  BOOLEAN     Valid[4];
  UINT32      Digest[4];
  UINT64      Size[4];
} INSTALL_SOURCE_DIGESTS;

STATIC INSTALL_SOURCE_DIGESTS  mSourceDigests;

VOID
InstallSetSelfVolume (
  IN EFI_HANDLE  VolumeHandle
  )
{
  if (mSelfVolume != VolumeHandle) {
    ZeroMem (&mSourceDigests, sizeof (mSourceDigests));
  }

  mSelfVolume = VolumeHandle;
}

//
// ---------------------------------------------------------------------------
// Small helpers.
// ---------------------------------------------------------------------------
//

STATIC
UINT16
ReadU16 (
  IN CONST UINT8  *Pointer
  )
{
  return (UINT16)((UINT16)Pointer[0] | ((UINT16)Pointer[1] << 8));
}

STATIC
UINT32
ReadU32 (
  IN CONST UINT8  *Pointer
  )
{
  return (UINT32)Pointer[0]
         | ((UINT32)Pointer[1] << 8)
         | ((UINT32)Pointer[2] << 16)
         | ((UINT32)Pointer[3] << 24);
}

STATIC
UINT64
ReadU64 (
  IN CONST UINT8  *Pointer
  )
{
  return (UINT64)ReadU32 (Pointer) | ((UINT64)ReadU32 (Pointer + 4) << 32);
}

STATIC
VOID
WriteU32 (
  OUT UINT8   *Pointer,
  IN  UINT32  Value
  )
{
  Pointer[0] = (UINT8)(Value);
  Pointer[1] = (UINT8)(Value >> 8);
  Pointer[2] = (UINT8)(Value >> 16);
  Pointer[3] = (UINT8)(Value >> 24);
}

STATIC
BOOLEAN
IsZero (
  IN CONST UINT8  *Buffer,
  IN UINTN        Length
  )
{
  UINTN  Index;

  for (Index = 0; Index < Length; Index++) {
    if (Buffer[Index] != 0) {
      return FALSE;
    }
  }

  return TRUE;
}

STATIC
BOOLEAN
IsPowerOfTwo (
  IN UINT32  Value
  )
{
  return (BOOLEAN)((Value != 0) && ((Value & (Value - 1)) == 0));
}

STATIC
VOID
Reason (
  IN OUT INSTALL_DISK  *Disk,
  IN CONST CHAR8       *Format,
  ...
  )
{
  VA_LIST  Marker;

  VA_START (Marker, Format);
  AsciiVSPrint (Disk->Reason, sizeof (Disk->Reason), Format, Marker);
  VA_END (Marker);
}

//
// ---------------------------------------------------------------------------
// The boot-class discriminator: can the FIRMWARE start a loader from this disk?
// ---------------------------------------------------------------------------
//
// Read the enum comment in Sse42HvInstall.h first.  Two facts, no model list:
// the device path nodes (NVMe / INT 13h vendor / ATA) and, for the log, the
// driver that produced the BlockIo.  Everything else is "unknown", and the
// screen says "not guaranteed" rather than guessing "bootable".
//

//
// The vendor node Int13BlockIoDxe installs (patch 0008 of hw/duet), carrying
// the BIOS drive number.  Its GUID is unique to that driver so the old
// single-drive BiosBlockIoDxe node cannot collide with it.
//
STATIC CONST EFI_GUID  mInt13BlockIoDevicePathGuid = {
  0x6f2a9c14, 0x3b7d, 0x4e58, { 0x9a, 0x61, 0x2c, 0x84, 0x7f, 0x05, 0xd3, 0x11 }
};

//
// Device-path spellings.  Numeric, like the rest of this file: the MdePkg
// macros have been renamed across releases, the UEFI values have not.
//
#define INSTALL_MESSAGING_DEVICE_PATH  0x03
#define INSTALL_MSG_ATAPI_DP           0x01
#define INSTALL_MSG_SATA_DP            0x12
#define INSTALL_MSG_NVME_DP            0x17
#define INSTALL_HARDWARE_DEVICE_PATH   0x01
#define INSTALL_HW_VENDOR_DP           0x04
#define INSTALL_VENDOR_GUID_BYTES      16

CONST CHAR8 *
InstallBootClassName (
  IN INSTALL_BOOT_CLASS  Class
  )
{
  switch (Class) {
    case InstallBootFirmware:
      return "boot";
    case InstallBootFirmwareCant:
      return "NO";
    default:
      return "?";
  }
}

INSTALL_BOOT_CLASS
InstallBootClassifyDevicePath (
  IN  CONST EFI_DEVICE_PATH_PROTOCOL  *Path,
  OUT CHAR8                           *Evidence  OPTIONAL,
  IN  UINTN                           Size
  )
{
  CONST EFI_DEVICE_PATH_PROTOCOL  *Node;
  BOOLEAN                         Nvme;
  BOOLEAN                         Int13;
  BOOLEAN                         Ata;
  UINT8                           DriveNumber;

  Nvme        = FALSE;
  Int13       = FALSE;
  Ata         = FALSE;
  DriveNumber = 0;

  for (Node = Path; (Node != NULL) && !IsDevicePathEnd (Node); Node = NextDevicePathNode (Node)) {
    if (DevicePathNodeLength (Node) < sizeof (EFI_DEVICE_PATH_PROTOCOL)) {
      break;                                  // malformed: stop, classify on what was seen
    }

    if (DevicePathType (Node) == INSTALL_MESSAGING_DEVICE_PATH) {
      if (DevicePathSubType (Node) == INSTALL_MSG_NVME_DP) {
        Nvme = TRUE;
      } else if ((DevicePathSubType (Node) == INSTALL_MSG_ATAPI_DP) ||
                 (DevicePathSubType (Node) == INSTALL_MSG_SATA_DP))
      {
        Ata = TRUE;
      }
    } else if ((DevicePathType (Node) == INSTALL_HARDWARE_DEVICE_PATH) &&
               (DevicePathSubType (Node) == INSTALL_HW_VENDOR_DP) &&
               (DevicePathNodeLength (Node) >=
                (sizeof (EFI_DEVICE_PATH_PROTOCOL) + INSTALL_VENDOR_GUID_BYTES)) &&
               (CompareMem (
                  (CONST UINT8 *)Node + sizeof (EFI_DEVICE_PATH_PROTOCOL),
                  &mInt13BlockIoDevicePathGuid,
                  INSTALL_VENDOR_GUID_BYTES
                  ) == 0))
    {
      Int13 = TRUE;
      if (DevicePathNodeLength (Node) >=
          (sizeof (EFI_DEVICE_PATH_PROTOCOL) + INSTALL_VENDOR_GUID_BYTES + 1))
      {
        DriveNumber = *((CONST UINT8 *)Node + sizeof (EFI_DEVICE_PATH_PROTOCOL) +
                        INSTALL_VENDOR_GUID_BYTES);
      }
    }
  }

  //
  // NVMe first, and deliberately: it is the one node that proves the producer
  // is NOT the firmware.  Even if another node looked bootable, the disk this
  // block device represents is reachable only through that NVMe driver.
  //
  if (Nvme) {
    if (Evidence != NULL) {
      AsciiSPrint (Evidence, Size,
                   "NVMe namespace in the device path: an NVMe driver produced this disk "
                   "and this firmware has none");
    }

    return InstallBootFirmwareCant;
  }

  if (Int13) {
    if (Evidence != NULL) {
      AsciiSPrint (Evidence, Size,
                   "Int13BlockIoDxe device path: the firmware's own INT 13h view (BIOS drive 0x%02x)",
                   (UINT32)DriveNumber);
    }

    return InstallBootFirmware;
  }

  if (Ata) {
    if (Evidence != NULL) {
      AsciiSPrint (Evidence, Size,
                   "ATA/AHCI device path: the firmware owns the controller");
    }

    return InstallBootFirmware;
  }

  if (Evidence != NULL) {
    AsciiSPrint (Evidence, Size,
                 "no INT 13h, NVMe or ATA node: the firmware boot is NOT guaranteed");
  }

  return InstallBootUnknown;
}

VOID
InstallProducerName (
  IN  INSTALL_DISK  *Disk,
  OUT CHAR8         *Buffer,
  IN  UINTN         Size
  )
{
  EFI_STATUS                             Status;
  EFI_OPEN_PROTOCOL_INFORMATION_ENTRY    *Entries;
  UINTN                                  Count;
  UINTN                                  Index;
  EFI_COMPONENT_NAME2_PROTOCOL           *Component;
  CHAR16                                 *Name;

  if ((Buffer == NULL) || (Size == 0)) {
    return;
  }

  Buffer[0] = '\0';
  Entries   = NULL;
  Count     = 0;

  Status = gBS->OpenProtocolInformation (
                  Disk->Handle,
                  &gEfiBlockIoProtocolGuid,
                  &Entries,
                  &Count
                  );
  if (EFI_ERROR (Status) || (Entries == NULL)) {
    return;
  }

  for (Index = 0; Index < Count; Index++) {
    if ((Entries[Index].Attributes & EFI_OPEN_PROTOCOL_BY_DRIVER) == 0) {
      continue;
    }

    Component = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (
                         Entries[Index].AgentHandle,
                         &gEfiComponentName2ProtocolGuid,
                         (VOID **)&Component
                         )) || (Component == NULL))
    {
      continue;
    }

    Name = NULL;
    if (!EFI_ERROR (Component->GetDriverName (Component, "en-US", &Name)) && (Name != NULL)) {
      AsciiSPrint (Buffer, Size, "%s", Name);
      FreePool (Name);
      break;
    }

    Name = NULL;
    if (!EFI_ERROR (Component->GetDriverName (Component, "eng", &Name)) && (Name != NULL)) {
      AsciiSPrint (Buffer, Size, "%s", Name);
      FreePool (Name);
      break;
    }
  }

  FreePool (Entries);

  if (Buffer[0] == '\0') {
    AsciiSPrint (Buffer, Size, "%a", "unknown");
  }
}

BOOLEAN
InstallNeedsFirmwareAdvisory (
  IN CONST INSTALL_DISK  *Disk
  )
{
  return (BOOLEAN)(Disk->BootClass == InstallBootFirmwareCant);
}

CONST CHAR8 *
InstallAdvisoryText (
  VOID
  )
{
  return "This disk is an NVMe drive. This machine's firmware cannot start from NVMe: "
         "it has no driver for it, so a boot loader written here would never run. "
         "You can still use this disk for the system itself. Recommended: install the "
         "boot loader on a disk the firmware can start (marked below), and this menu "
         "will then start your system from the NVMe.";
}

STATIC
EFI_STATUS
ReadSectors (
  IN  INSTALL_DISK  *Disk,
  IN  UINT64        Lba,
  IN  UINTN         Bytes,
  OUT VOID          *Buffer
  )
{
  return Disk->BlockIo->ReadBlocks (
                            Disk->BlockIo,
                            Disk->BlockIo->Media->MediaId,
                            Lba,
                            Bytes,
                            Buffer
                            );
}
STATIC
EFI_STATUS
WriteSectors (
  IN INSTALL_DISK  *Disk,
  IN UINT64        Lba,
  IN UINTN         Bytes,
  IN CONST VOID    *Buffer
  )
{
  EFI_STATUS  Status;

  Status = Disk->BlockIo->WriteBlocks (
                                   Disk->BlockIo,
                                   Disk->BlockIo->Media->MediaId,
                                   Lba,
                                   Bytes,
                                   (VOID *)(UINTN)Buffer
                                   );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  return Disk->BlockIo->FlushBlocks (Disk->BlockIo);
}

/**
  Is Candidate a node-by-node prefix of Path?  A volume's device path is the
  disk's path plus a hard-drive node, so this is how a partition is matched to
  the disk it belongs to.
**/
STATIC
BOOLEAN
DevicePathHasPrefix (
  IN CONST EFI_DEVICE_PATH_PROTOCOL  *Path,
  IN CONST EFI_DEVICE_PATH_PROTOCOL  *Candidate
  )
{
  UINTN  Length;

  if ((Path == NULL) || (Candidate == NULL)) {
    return FALSE;
  }

  while (!IsDevicePathEnd (Candidate)) {
    if (IsDevicePathEnd (Path)) {
      return FALSE;
    }

    Length = (UINTN)DevicePathNodeLength (Candidate);
    if ((UINTN)DevicePathNodeLength (Path) != Length) {
      return FALSE;
    }

    if (CompareMem (Path, Candidate, Length) != 0) {
      return FALSE;
    }

    Path      = NextDevicePathNode (Path);
    Candidate = NextDevicePathNode (Candidate);
  }

  return TRUE;
}

STATIC
UINT32
DevicePathPartitionNumber (
  IN CONST EFI_DEVICE_PATH_PROTOCOL  *Path
  )
{
  CONST EFI_DEVICE_PATH_PROTOCOL  *Node;

  for (Node = Path; (Node != NULL) && !IsDevicePathEnd (Node);
       Node = NextDevicePathNode (Node))
  {
    if ((DevicePathType (Node) == MEDIA_DEVICE_PATH) &&
        (DevicePathSubType (Node) == INSTALL_MEDIA_HARDDRIVE_DP))
    {
      return (UINT32)((CONST HARDDRIVE_DEVICE_PATH *)Node)->PartitionNumber;
    }
  }

  return 0;
}

/**
  The EFI_SIMPLE_FILE_SYSTEM_PROTOCOL handle of a disk's partition, or NULL.
**/
STATIC
EFI_HANDLE
FindPartitionVolume (
  IN INSTALL_DISK  *Disk,
  IN UINT32        PartitionNumber
  )
{
  EFI_HANDLE                       *Handles;
  UINTN                            Count;
  UINTN                            Index;
  EFI_DEVICE_PATH_PROTOCOL         *DiskPath;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *SimpleFs;
  EFI_HANDLE                       Found;

  Handles  = NULL;
  Count    = 0;
  Found    = NULL;
  DiskPath = DevicePathFromHandle (Disk->Handle);

  if (EFI_ERROR (gBS->LocateHandleBuffer (
                        ByProtocol,
                        &gEfiSimpleFileSystemProtocolGuid,
                        NULL,
                        &Count,
                        &Handles
                        )))
  {
    return NULL;
  }

  for (Index = 0; Index < Count; Index++) {
    EFI_DEVICE_PATH_PROTOCOL  *VolumePath;

    VolumePath = DevicePathFromHandle (Handles[Index]);
    if (VolumePath == NULL) {
      continue;
    }

    if (DevicePathPartitionNumber (VolumePath) != PartitionNumber) {
      continue;
    }

    if (!DevicePathHasPrefix (VolumePath, DiskPath)) {
      continue;
    }

    SimpleFs = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&SimpleFs))) {
      continue;
    }

    Found = Handles[Index];
    break;
  }

  FreePool (Handles);
  return Found;
}

STATIC
VOID
NameFromDevicePath (
  IN OUT INSTALL_DISK  *Disk,
  IN UINTN             Index
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *Path;
  CHAR16                    *Text;
  UINTN                     Length;

  Disk->PathText[0] = L'\0';
  Path              = DevicePathFromHandle (Disk->Handle);
  if (Path != NULL) {
    Text = ConvertDevicePathToText (Path, FALSE, FALSE);
    if (Text != NULL) {
      Length = StrLen (Text);
      if (Length >= INSTALL_PATH_CHARS) {
        Length = INSTALL_PATH_CHARS - 1;
      }

      CopyMem (Disk->PathText, Text, Length * sizeof (CHAR16));
      Disk->PathText[Length] = L'\0';
      FreePool (Text);
    }
  }

  if (Disk->Bytes >= ((UINT64)1 << 30)) {
    UnicodeSPrint (
      Disk->Name,
      sizeof (Disk->Name),
      L"disk %d %a %ld GiB",
      (UINT32)Index,
      Disk->ReadOnly ? "ro" : "rw",
      Disk->Bytes >> 30
      );
  } else {
    UnicodeSPrint (
      Disk->Name,
      sizeof (Disk->Name),
      L"disk %d %a %ld MiB",
      (UINT32)Index,
      Disk->ReadOnly ? "ro" : "rw",
      Disk->Bytes >> 20
      );
  }
}

//
// ---------------------------------------------------------------------------
// GPT parsing.
// ---------------------------------------------------------------------------
//

STATIC
EFI_STATUS
ReadAndCheckGpt (
  IN  INSTALL_DISK  *Disk,
  OUT UINT32        *EntryCount
  )
{
  EFI_STATUS  Status;
  UINT32      HeaderSize;
  UINT32      EntryLba;
  UINT32      EntrySize;
  UINT32      Crc;
  UINT32      StoredCrc;
  UINT8       Saved[4];

  Status = ReadSectors (Disk, 1, INSTALL_SECTOR, mSector);
  if (EFI_ERROR (Status)) {
    Reason (Disk, "cannot read the GPT header at LBA 1 (%r)", Status);
    return Status;
  }

  if (CompareMem (mSector, GPT_SIG, 8) != 0) {
    Reason (Disk, "no GPT header at LBA 1");
    return EFI_NOT_FOUND;
  }

  HeaderSize = ReadU32 (mSector + 12);
  if ((HeaderSize < GPT_HEADER_SIZE) || (HeaderSize > INSTALL_SECTOR)) {
    Reason (Disk, "GPT header size %d is out of range", HeaderSize);
    return EFI_VOLUME_CORRUPTED;
  }

  StoredCrc = ReadU32 (mSector + 16);
  CopyMem (Saved, mSector + 16, 4);
  ZeroMem (mSector + 16, 4);
  Crc = (UINT32)CalculateCrc32 (mSector, HeaderSize);
  CopyMem (mSector + 16, Saved, 4);
  if (Crc != StoredCrc) {
    Reason (Disk, "GPT header CRC32 0x%08x != stored 0x%08x", Crc, StoredCrc);
    return EFI_VOLUME_CORRUPTED;
  }

  if (ReadU64 (mSector + GPT_OFF_MY_LBA) != 1) {
    Reason (Disk, "GPT MyLBA is not 1");
    return EFI_VOLUME_CORRUPTED;
  }

  *EntryCount = ReadU32 (mSector + GPT_OFF_ENTRY_COUNT);
  EntrySize   = ReadU32 (mSector + GPT_OFF_ENTRY_SIZE);
  EntryLba    = ReadU32 (mSector + GPT_OFF_ENTRY_LBA);

  if ((EntrySize != GPT_ENTRY_BYTES) || (*EntryCount == 0) || (*EntryCount > GPT_MAX_ENTRIES)) {
    Reason (
      Disk,
      "GPT entry array is %d x %d bytes; this feature reads at most %d x %d",
      *EntryCount, EntrySize, GPT_MAX_ENTRIES, GPT_ENTRY_BYTES
      );
    return EFI_VOLUME_CORRUPTED;
  }

  if (EntryLba == 0) {
    Reason (Disk, "GPT PartitionEntryLBA is zero");
    return EFI_VOLUME_CORRUPTED;
  }

  Status = ReadSectors (
             Disk,
             (UINT64)EntryLba,
             (UINTN)(*EntryCount * GPT_ENTRY_BYTES + INSTALL_SECTOR - 1) & ~(INSTALL_SECTOR - 1),
             mEntries
             );
  if (EFI_ERROR (Status)) {
    Reason (Disk, "cannot read the GPT entry array (%r)", Status);
    return Status;
  }

  Crc = (UINT32)CalculateCrc32 (mEntries, *EntryCount * GPT_ENTRY_BYTES);
  if (Crc != ReadU32 (mSector + GPT_OFF_ENTRY_CRC)) {
    Reason (Disk, "GPT entry array CRC32 0x%08x != stored 0x%08x",
            Crc, ReadU32 (mSector + GPT_OFF_ENTRY_CRC));
    return EFI_VOLUME_CORRUPTED;
  }

  return EFI_SUCCESS;
}

/**
  Rebuild the VBR this build would write for this ESP, from the ESP's CURRENT
  boot sector.  Grafting is idempotent, so comparing the result with the
  current sector is exactly the "is the ESP's boot sector this build's?" test.
**/
STATIC
VOID
ExpectedEspVbr (
  IN  INSTALL_DISK  *Disk,
  IN  CONST UINT8   *CurrentSector,
  OUT UINT8         *Vbr
  )
{
  CopyMem (Vbr, mSse42HvBs32Vbr, INSTALL_SECTOR);
  CopyMem (Vbr + 3, CurrentSector + 3, 87);       // bytes 3..89: the ESP's BPB
  WriteU32 (Vbr + BPB_OFF_HIDDEN, (UINT32)Disk->EspFirstLba);
  WriteU32 (Vbr + BPB_VBR_LBA_OFFSET, 0);
  Vbr[510] = 0x55;
  Vbr[511] = 0xAA;
}

//
// ---------------------------------------------------------------------------
// ESP structures.
// ---------------------------------------------------------------------------
//

/**
  Count free clusters by walking the FAT.  Bounded: a FAT larger than 4 MiB is
  reported as "cannot measure" instead of being read for seconds.
**/
STATIC
EFI_STATUS
FatFreeClusters (
  IN  INSTALL_DISK  *Disk,
  IN  UINT64        FatLba,
  IN  UINT32        FatSectors,
  IN  UINT32        Clusters,
  OUT UINT64        *FreeClusters
  )
{
  EFI_STATUS  Status;
  UINT32      Sector;
  UINT32      Index;
  UINT64      Free;

  if (FatSectors > (4u * 1024u * 1024u / INSTALL_SECTOR)) {
    return EFI_UNSUPPORTED;
  }

  Free = 0;
  for (Sector = 0; Sector < FatSectors; Sector++) {
    Status = ReadSectors (Disk, FatLba + Sector, INSTALL_SECTOR, mSector2);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    for (Index = 0; Index + 4 <= INSTALL_SECTOR; Index += 4) {
      UINT32  Cluster;
      UINT32  Entry;

      Cluster = Sector * (INSTALL_SECTOR / 4) + Index / 4;
      if ((Cluster < 2) || (Cluster >= Clusters + 2)) {
        continue;
      }

      Entry = ReadU32 (mSector2 + Index) & 0x0FFFFFFF;
      if (Entry == 0) {
        Free++;
      }
    }
  }

  *FreeClusters = Free;
  return EFI_SUCCESS;
}

/**
  Read the ESP's boot sector and BPB, measure the free space, and check that
  the root-directory window the boot sector scans can hold this feature's
  entries.  Read-only.
**/
STATIC
EFI_STATUS
ReadEspStructures (
  IN OUT INSTALL_DISK  *Disk
  )
{
  EFI_STATUS  Status;
  UINT32      BytesPerSec;
  UINT32      SecPerClus;
  UINT32      Reserved;
  UINT32      NumFats;
  UINT32      FatSz16;
  UINT32      FatSz32;
  UINT32      RootClus;
  UINT32      Clusters;
  UINT64      FatLba;
  UINT64      Free;
  UINTN       Window;
  UINTN       Offset;
  UINTN       Slots;
  UINTN       Used;
  UINTN       Needed;
  BOOLEAN     Loader;
  BOOLEAN     NvStore;
  UINT64      RootLba;

  Disk->EspBpbValid  = FALSE;
  Disk->EspFat32     = FALSE;
  Disk->EspFreeKnown = FALSE;
  Disk->EspFreeBytes = 0;
  Disk->EspRootWindow = FALSE;

  Status = ReadSectors (Disk, Disk->EspFirstLba, INSTALL_SECTOR, mSector);
  if (EFI_ERROR (Status)) {
    Reason (Disk, "cannot read the ESP boot sector (%r)", Status);
    return Status;
  }

  if ((mSector[510] != 0x55) || (mSector[511] != 0xAA)) {
    Reason (Disk, "the ESP boot sector has no 0x55AA signature");
    return EFI_VOLUME_CORRUPTED;
  }

  BytesPerSec = ReadU16 (mSector + BPB_OFF_BYTES_PER_SEC);
  SecPerClus  = mSector[BPB_OFF_SEC_PER_CLUS];
  Reserved    = ReadU16 (mSector + BPB_OFF_RESERVED);
  NumFats     = mSector[BPB_OFF_NUM_FATS];
  FatSz16     = ReadU16 (mSector + BPB_OFF_FAT_SIZE_16);
  FatSz32     = ReadU32 (mSector + BPB_OFF_FAT_SIZE_32);
  RootClus    = ReadU32 (mSector + BPB_OFF_ROOT_CLUS);

  if ((BytesPerSec != INSTALL_SECTOR) || !IsPowerOfTwo (SecPerClus) ||
      (Reserved == 0) || (NumFats < 1) || (NumFats > 2))
  {
    Reason (Disk, "the ESP boot sector is not a valid FAT BPB");
    return EFI_VOLUME_CORRUPTED;
  }

  if (FatSz16 != 0) {
    Reason (
      Disk,
      "the ESP is FAT16 (FATSz16=%d): this release installs to FAT32 ESPs only - "
      "DUET's FAT16 boot sector loads EFILDR16 and uses CHS reads; see hw/install/README.md",
      FatSz16
      );
    return EFI_UNSUPPORTED;
  }

  if ((FatSz32 == 0) || (RootClus < 2)) {
    Reason (Disk, "the ESP has no FAT32 geometry (FATSz32=%d root=%d)", FatSz32, RootClus);
    return EFI_VOLUME_CORRUPTED;
  }

  Disk->EspSectorsPerCluster = SecPerClus;
  Disk->EspClusterBytes      = SecPerClus * INSTALL_SECTOR;
  Disk->EspBpbValid          = TRUE;
  Disk->EspFat32             = TRUE;

  ExpectedEspVbr (Disk, mSector, mSector2);
  Disk->EspVbrOurs = (BOOLEAN)(CompareMem (mSector, mSector2, INSTALL_SECTOR) == 0);

  if (Disk->EspLastLba <= Disk->EspFirstLba) {
    Reason (Disk, "the ESP partition entry has an empty LBA range");
    return EFI_VOLUME_CORRUPTED;
  }

  Clusters = (UINT32)(((Disk->EspLastLba - Disk->EspFirstLba + 1)
                       - Reserved - (UINT64)NumFats * FatSz32) / SecPerClus);
  if (Clusters < 2) {
    Reason (Disk, "the ESP has no clusters");
    return EFI_VOLUME_CORRUPTED;
  }

  //
  // Free space: the FSInfo hint when it is plausible, otherwise an exact walk
  // of the FAT.  Both are read-only.
  //
  FatLba = Disk->EspFirstLba + Reserved;
  Status = ReadSectors (Disk, Disk->EspFirstLba + 1, INSTALL_SECTOR, mSector2);
  if (!EFI_ERROR (Status) &&
      (ReadU32 (mSector2 + 0) == 0x41615252) &&
      (ReadU32 (mSector2 + 484) == 0x61417272) &&
      (ReadU32 (mSector2 + 488) != 0xFFFFFFFF) &&
      (ReadU32 (mSector2 + 488) <= Clusters))
  {
    Disk->EspFreeBytes = (UINT64)ReadU32 (mSector2 + 488) * Disk->EspClusterBytes;
    Disk->EspFreeKnown = TRUE;
  } else if (!EFI_ERROR (FatFreeClusters (Disk, FatLba, FatSz32, Clusters, &Free))) {
    Disk->EspFreeBytes = Free * Disk->EspClusterBytes;
    Disk->EspFreeKnown = TRUE;
  }

  //
  // The root-directory window.  bs32 reads exactly ONE CLUSTER of the root
  // directory and scans it (hw/duet/README.md records the patch that made it
  // one cluster).  If the entries this feature needs cannot fit there, the
  // installed disk would not boot - so this is a precondition, not a
  // postcondition.
  //
  RootLba = Disk->EspFirstLba + Reserved + (UINT64)NumFats * FatSz32
            + ((UINT64)RootClus - 2) * SecPerClus;
  Window = SecPerClus * INSTALL_SECTOR;
  if (Window > sizeof (mChunk)) {
    Window = sizeof (mChunk);
  }

  Status = ReadSectors (Disk, RootLba, Window, mChunk);
  if (EFI_ERROR (Status)) {
    Reason (Disk, "cannot read the ESP root directory (%r)", Status);
    return Status;
  }

  Slots  = Window / 32;
  Used   = 0;
  Loader = FALSE;
  NvStore = FALSE;
  for (Offset = 0; Offset < Slots * 32; Offset += 32) {
    if (mChunk[Offset] == 0x00) {
      break;
    }

    if ((mChunk[Offset] == 0xE5) || ((mChunk[Offset + 11] & 0x3F) == 0x0F)) {
      continue;                        // deleted, or a long-name slot
    }

    Used++;
    if (CompareMem (mChunk + Offset, "EFILDR20   ", 11) == 0) {
      Loader = TRUE;
    }

    if (CompareMem (mChunk + Offset, "EFIVAR  BIN", 11) == 0) {
      NvStore = TRUE;
    }
  }

  //
  // Entries this feature will add: the loader, the NV store, and at most two
  // more (the driver file and the EFI directory).  An ESP that already carries
  // the files needs no new entries, so a healthy disk always passes.
  //
  Needed = (Loader ? 0 : 1) + (NvStore ? 0 : 1) + 2;
  Disk->EspRootSlots = (UINT32)Slots;
  Disk->EspRootUsed  = (UINT32)Used;
  Disk->EspRootWindow = (BOOLEAN)((Used + Needed) <= Slots);
  if (!Disk->EspRootWindow) {
    Reason (
      Disk,
      "the ESP root directory uses %d of the %d entries bs32 scans (in its first "
      "cluster) and %d more are needed",
      Disk->EspRootUsed, Disk->EspRootSlots, (UINT32)Needed
      );
    return EFI_BUFFER_TOO_SMALL;
  }

  return EFI_SUCCESS;
}

STATIC
BOOLEAN
EspFileExists (
  IN  EFI_FILE_PROTOCOL  *Root,
  IN  CONST CHAR16       *Path,
  OUT UINT64             *Size OPTIONAL
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *File;
  EFI_FILE_INFO      *Info;
  UINT8              Buffer[sizeof (EFI_FILE_INFO) + 256];
  UINTN              BufferSize;

  File   = NULL;
  Status = Root->Open (Root, &File, (CHAR16 *)Path, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status) || (File == NULL)) {
    return FALSE;
  }

  if (Size != NULL) {
    Info       = (EFI_FILE_INFO *)Buffer;
    BufferSize = sizeof (Buffer);
    if (!EFI_ERROR (File->GetInfo (File, &gEfiFileInfoGuid, &BufferSize, Buffer)) &&
        ((Info->Attribute & EFI_FILE_DIRECTORY) == 0))
    {
      *Size = Info->FileSize;
    } else {
      *Size = 0;
    }
  }

  File->Close (File);
  return TRUE;
}

STATIC
EFI_STATUS
OpenRoot (
  IN  INSTALL_DISK      *Disk,
  OUT EFI_FILE_PROTOCOL **Root
  )
{
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *SimpleFs;
  EFI_STATUS                       Status;

  *Root    = NULL;
  SimpleFs = NULL;

  if (Disk->EspVolumeHandle == NULL) {
    return EFI_NOT_FOUND;
  }

  Status = gBS->HandleProtocol (Disk->EspVolumeHandle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&SimpleFs);
  if (EFI_ERROR (Status) || (SimpleFs == NULL)) {
    return Status;
  }

  return SimpleFs->OpenVolume (SimpleFs, Root);
}

//
// Defined after the file-transfer helpers, used by AnalyseDisk() through these
// prototypes: the scan is what makes "healthy" mean "contents match".
//
STATIC
EFI_STATUS
FileDigest (
  IN  EFI_FILE_PROTOCOL  *Root,
  IN  CONST CHAR16       *Path,
  OUT UINT32             *Digest,
  OUT UINT64             *Size
  );

STATIC
EFI_STATUS
FindSourceVolume (
  IN  INSTALL_DISK  *Disk,
  OUT EFI_HANDLE    *VolumeHandle
  );

STATIC
VOID
CompareEspContents (
  IN OUT INSTALL_DISK  *Disk
  );

STATIC
VOID
CheckEspFiles (
  IN OUT INSTALL_DISK  *Disk
  )
{
  EFI_FILE_PROTOCOL  *Root;
  EFI_STATUS         Status;

  Disk->HaveLoader  = FALSE;
  Disk->HaveNvStore = FALSE;
  Disk->HaveDriver  = FALSE;
  Disk->HaveMenu    = FALSE;

  Status = OpenRoot (Disk, &Root);
  if (EFI_ERROR (Status) || (Root == NULL)) {
    return;
  }

  Disk->HaveLoader  = EspFileExists (Root, INSTALL_LOADER_NAME, NULL);
  Disk->HaveNvStore = EspFileExists (Root, INSTALL_NVSTORE_NAME, &Disk->NvStoreBytes);
  Disk->HaveDriver  = EspFileExists (Root, INSTALL_DRIVER_NAME, NULL);
  Disk->HaveMenu    = EspFileExists (Root, INSTALL_MENU_NAME, NULL);

  Disk->BackupPresent  = EspFileExists (Root, INSTALL_BACKUP_SECTORS_FILE, NULL);
  Disk->BackupComplete = (BOOLEAN)(Disk->BackupPresent &&
                                   EspFileExists (Root, INSTALL_BACKUP_VBR_FILE, NULL));

  Root->Close (Root);
}

/**
  Fill in one disk's structure.  Read-only: no path through this function writes.

  The analysis fields are reset first, because InstallRescan() runs the same
  function over a structure that has already been analysed.
**/
STATIC
VOID
AnalyseDisk (
  IN OUT INSTALL_DISK  *Disk
  )
{
  EFI_STATUS  Status;
  UINTN       Index;
  UINT32      EntryCount;
  UINT32      Protected;
  UINT32      Real;
  UINT32      Ldm;

  Disk->ProtectiveMbr  = FALSE;
  Disk->HybridMbr      = FALSE;
  Disk->LegacyMbr      = FALSE;
  Disk->GptValid       = FALSE;
  Disk->DynamicDisk    = FALSE;
  Disk->BitLocker      = FALSE;
  Disk->BitLockerPartition = 0;
  Disk->PartitionCount = 0;
  Disk->EspCount       = 0;
  Disk->EspIndex       = 0;
  Disk->EspFirstLba    = 0;
  Disk->EspLastLba     = 0;
  Disk->EspPartitionNumber = 0;
  Disk->EspFat32       = FALSE;
  Disk->EspBpbValid    = FALSE;
  Disk->EspVbrOurs     = FALSE;
  Disk->EspRootWindow  = FALSE;
  Disk->EspRootSlots   = 0;
  Disk->EspRootUsed    = 0;
  Disk->EspFreeBytes   = 0;
  Disk->EspFreeKnown   = FALSE;
  Disk->EspVolumeHandle = NULL;
  Disk->EspClusterBytes = 0;
  Disk->EspSectorsPerCluster = 0;
  Disk->MbrKind        = InstallMbrZero;
  Disk->Stage1Present  = FALSE;
  Disk->HaveLoader     = FALSE;
  Disk->HaveNvStore    = FALSE;
  Disk->HaveDriver     = FALSE;
  Disk->HaveMenu       = FALSE;
  Disk->FilesPresent   = FALSE;
  Disk->BackupPresent  = FALSE;
  Disk->BackupComplete = FALSE;
  Disk->UefiBootable   = FALSE;
  Disk->LoaderOk       = FALSE;
  Disk->NvStoreOk      = FALSE;
  Disk->DriverOk       = FALSE;
  Disk->MenuOk         = FALSE;
  Disk->FilesDiffer    = FALSE;
  Disk->ContentsCompared = FALSE;
  Disk->SameSourceVolume = FALSE;
  Disk->NvStoreBytes   = 0;
  Disk->CompareBytes   = 0;
  Disk->Verdict        = InstallVerdictNotInstallable;
  Disk->Reason[0]      = '\0';

  if (Disk->BlockSize != INSTALL_SECTOR) {
    Reason (Disk, "logical block size is %d, not 512", Disk->BlockSize);
    return;
  }

  if (Disk->Bytes < (UINT64)64 * 1024 * 1024) {
    Reason (Disk, "the disk is %ld MiB; smaller than this feature accepts", Disk->Bytes >> 20);
    return;
  }

  Status = ReadSectors (Disk, 0, INSTALL_SECTOR, mSector);
  if (EFI_ERROR (Status)) {
    Reason (Disk, "cannot read sector 0 (%r)", Status);
    return;
  }

  if ((mSector[510] != 0x55) || (mSector[511] != 0xAA)) {
    Reason (Disk, "sector 0 has no 0x55AA signature");
    return;
  }

  if (CompareMem (mSector, mSse42HvStage1, INSTALL_CODE_AREA) == 0) {
    Disk->MbrKind       = InstallMbrOurs;
    Disk->Stage1Present = TRUE;
  } else if (IsZero (mSector, INSTALL_CODE_AREA)) {
    Disk->MbrKind = InstallMbrZero;
  } else {
    Disk->MbrKind = InstallMbrForeign;
  }

  Protected = 0;
  Real      = 0;
  Ldm       = 0;
  for (Index = 0; Index < 4; Index++) {
    UINT8  Type;

    Type = mSector[446 + Index * 16 + 4];
    if (Type == 0x00) {
      continue;
    }

    if (Type == 0xEE) {
      Protected++;
    } else {
      Real++;
      if (Type == 0x42) {
        Ldm++;
      }
    }
  }

  Disk->ProtectiveMbr = (BOOLEAN)((Protected == 1) && (Real == 0));
  Disk->HybridMbr     = (BOOLEAN)((Protected >= 1) && (Real >= 1));
  Disk->LegacyMbr     = (BOOLEAN)((Protected == 0) && (Real >= 1));
  Disk->DynamicDisk   = (BOOLEAN)(Ldm > 0);

  if (Disk->LegacyMbr) {
    Reason (
      Disk,
      "MBR partition table, not a GPT: convert with Windows' MBR2GPT first "
      "(this feature never converts a disk)"
      );
    return;
  }

  if (Disk->HybridMbr) {
    Reason (Disk, "the MBR is a HYBRID (0xEE plus %d real entries): refused", Real);
    return;
  }

  if (!Disk->ProtectiveMbr) {
    Reason (Disk, "the MBR has no single protective 0xEE entry");
    return;
  }

  if (Disk->DynamicDisk) {
    Reason (Disk, "the MBR marks the disk as dynamic (LDM metadata, type 0x42)");
    return;
  }

  Status = ReadAndCheckGpt (Disk, &EntryCount);
  if (EFI_ERROR (Status)) {
    return;
  }

  Disk->GptValid = TRUE;

  for (Index = 0; Index < EntryCount; Index++) {
    CONST UINT8  *Entry = &mEntries[Index * GPT_ENTRY_BYTES];
    UINT64       First;
    UINT64       Last;

    if (IsZero (Entry + ENTRY_OFF_TYPE, 16)) {
      continue;
    }

    Disk->PartitionCount++;
    First = ReadU64 (Entry + ENTRY_OFF_FIRST_LBA);
    Last  = ReadU64 (Entry + ENTRY_OFF_LAST_LBA);

    if ((CompareMem (Entry + ENTRY_OFF_TYPE, mLdmMetaGuid, 16) == 0) ||
        (CompareMem (Entry + ENTRY_OFF_TYPE, mLdmDataGuid, 16) == 0))
    {
      Disk->DynamicDisk = TRUE;
    }

    if (CompareMem (Entry + ENTRY_OFF_TYPE, mEspTypeGuid, 16) == 0) {
      Disk->EspCount++;
      if (Disk->EspCount == 1) {
        Disk->EspIndex           = Index;
        Disk->EspFirstLba        = First;
        Disk->EspLastLba         = Last;
        Disk->EspPartitionNumber = (UINT32)(Index + 1);
      }

      continue;
    }

    //
    // BitLocker: -FVE-FS- in the OEM field of an NTFS boot sector on a
    // basic-data partition.  A metadata block somewhere else is NOT detected;
    // hw/install/README.md says so.
    //
    if ((CompareMem (Entry + ENTRY_OFF_TYPE, mBasicDataGuid, 16) == 0) &&
        !Disk->BitLocker && (First != 0))
    {
      if (!EFI_ERROR (ReadSectors (Disk, First, INSTALL_SECTOR, mChunk)) &&
          (CompareMem (mChunk + 3, "-FVE-FS-", 8) == 0))
      {
        Disk->BitLocker          = TRUE;
        Disk->BitLockerPartition = (UINT32)(Index + 1);
      }
    }
  }

  if (Disk->DynamicDisk) {
    Reason (Disk, "the GPT carries dynamic-disk (LDM) metadata partitions");
    return;
  }

  if (Disk->BitLocker) {
    Reason (
      Disk,
      "BitLocker is detected on partition %d (-FVE-FS-): suspend it "
      "(manage-bde -protectors -disable) and re-run",
      Disk->BitLockerPartition
      );
    return;
  }

  if (Disk->EspCount == 0) {
    Reason (Disk, "no EFI System Partition (type C12A7328-F81F-11D2-BA4B-00A0C93EC93B)");
    return;
  }

  if (Disk->EspCount > 1) {
    Reason (Disk, "%d ESP partitions on this disk: ambiguous, refused", Disk->EspCount);
    return;
  }

  if (Disk->ReadOnly) {
    Reason (Disk, "the device is read-only");
    return;
  }

  Disk->EspVolumeHandle = FindPartitionVolume (Disk, Disk->EspPartitionNumber);
  if (Disk->EspVolumeHandle == NULL) {
    Reason (
      Disk,
      "the ESP is not mounted (no EFI_SIMPLE_FILE_SYSTEM_PROTOCOL on partition %d)",
      Disk->EspPartitionNumber
      );
    return;
  }

  //
  // Read the ESP's files first: whether the disk is UEFI-bootable is
  // independent of the legacy install verdict (and of the FAT32 refusal
  // below), and a user checking a disk after a Windows update needs that
  // answer even on a disk this feature would not install to.
  //
  CheckEspFiles (Disk);
  Disk->FilesPresent = (BOOLEAN)(Disk->HaveLoader && Disk->HaveNvStore &&
                                 Disk->HaveDriver && Disk->HaveMenu);
  Disk->UefiBootable = (BOOLEAN)((Disk->EspVolumeHandle != NULL) && Disk->HaveMenu);

  Status = ReadEspStructures (Disk);
  if (EFI_ERROR (Status)) {
    return;
  }

  if (!Disk->EspFreeKnown) {
    Reason (Disk, "cannot measure the ESP free space (FSInfo invalid, FAT too large to walk)");
    return;
  }

  if (Disk->EspFreeBytes < INSTALL_FREE_FLOOR) {
    Reason (Disk, "the ESP has %ld KiB free; this feature needs %ld KiB",
            Disk->EspFreeBytes >> 10, (UINT64)(INSTALL_FREE_FLOOR >> 10));
    return;
  }

  if (Disk->Stage1Present && Disk->FilesPresent) {
    //
    // The four files are all there; now prove they are THIS build's.  Size
    // and digest are compared against the volume the menu was loaded from
    // (the same source install/repair copies from), so a replaced boot loader
    // cannot pass as healthy.  Still read-only.
    //
    CompareEspContents (Disk);

    if (Disk->FilesDiffer) {
      if (Disk->NvStoreOk && Disk->LoaderOk && Disk->DriverOk && !Disk->MenuOk) {
        //
        // The sharpest content break, and its own verdict: everything else on
        // the ESP is this build's, and only \EFI\BOOT\BOOTX64.EFI - the file
        // the legacy chain loads last - is something else.  The disk boots,
        // but not through this menu, so the hypervisor never runs.  Say that,
        // in those words; the user asked for this sentence, not "contents
        // differ".
        //
        Disk->Verdict = InstallVerdictHypervisorBypassed;
        Reason (
          Disk,
          "\\EFI\\BOOT\\BOOTX64.EFI was replaced (size/digest mismatch): this disk will "
          "boot without the hypervisor"
          );
        return;
      }

      Disk->Verdict = InstallVerdictFilesDiffer;
      if (!Disk->NvStoreOk) {
        Reason (
          Disk,
          "\\EFIVAR.BIN is %ld bytes, expected %d: the live NV store is not this build's "
          "(install/repair refuses to replace it)",
          Disk->NvStoreBytes, INSTALL_NV_STORE_BYTES
          );
      } else if (!Disk->MenuOk) {
        //
        // The boot loader is the file a Windows feature update or bcdboot
        // replaces with bootmgfw.efi.  Name it, and say what it means: the disk
        // boots, but not through this hypervisor.
        //
        if (Disk->LoaderOk && Disk->DriverOk) {
          Reason (
            Disk,
            "\\EFI\\BOOT\\BOOTX64.EFI differs (boot loader replaced?) - run install/repair from the stick"
            );
        } else {
          Reason (
            Disk,
            "\\EFI\\BOOT\\BOOTX64.EFI differs (boot loader replaced?); also %a%a - "
            "run install/repair from the stick",
            Disk->LoaderOk ? "" : "\\EFILDR20 ",
            Disk->DriverOk ? "" : "\\Sse42HvDxe.efi "
            );
        }
      } else {
        Reason (
          Disk,
          "%a%a differ from this build's - run install/repair from the stick",
          Disk->LoaderOk ? "" : "\\EFILDR20 ",
          Disk->DriverOk ? "" : "\\Sse42HvDxe.efi "
          );
      }

      return;
    }

    Disk->Verdict = InstallVerdictHealthy;
    if (!Disk->BackupComplete) {
      Reason (Disk, "installed, but the backup in \\SSE42HV\\backup is incomplete: run repair");
    } else if (!Disk->EspVbrOurs) {
      Reason (Disk, "installed, but the ESP boot sector is not this build's: run repair");
    } else if (!Disk->ContentsCompared) {
      if (Disk->SameSourceVolume) {
        Reason (
          Disk,
          "the source volume is this same ESP: file contents were not independently compared "
          "(boot the stick to check them)"
          );
      } else {
        Reason (Disk, "the source volume could not be read: the ESP files' contents were not compared");
      }
    }

    return;
  }

  if (Disk->Stage1Present) {
    Disk->Verdict = InstallVerdictFilesMissing;
    Reason (Disk, "stage 1 is present; missing on the ESP: %a%a%a%a",
            Disk->HaveLoader ? "" : "\\EFILDR20 ",
            Disk->HaveNvStore ? "" : "\\EFIVAR.BIN ",
            Disk->HaveDriver ? "" : "\\Sse42HvDxe.efi ",
            Disk->HaveMenu ? "" : "\\EFI\\BOOT\\BOOTX64.EFI");
    return;
  }

  if (Disk->FilesPresent) {
    Disk->Verdict = InstallVerdictStage1Missing;
    Reason (Disk, "the ESP is ready; the MBR code area holds no stage 1%a",
            (Disk->MbrKind == InstallMbrForeign) ? " (it holds another boot manager)" : "");
    return;
  }

  Disk->Verdict = InstallVerdictBothMissing;
  Reason (Disk, "nothing installed yet: the ESP is ready, the MBR code area is %a",
          (Disk->MbrKind == InstallMbrForeign) ? "another boot manager's" : "zeroes");
}

//
// ---------------------------------------------------------------------------
// The public scan API.
// ---------------------------------------------------------------------------
//

EFI_STATUS
InstallScan (
  OUT INSTALL_DISK  *Disks,
  IN  UINTN         MaxDisks,
  OUT UINTN         *Count
  )
{
  EFI_HANDLE  *Handles;
  UINTN       HandleCount;
  UINTN       Index;

  *Count  = 0;
  Handles = NULL;

  if (EFI_ERROR (gBS->LocateHandleBuffer (
                        ByProtocol,
                        &gEfiBlockIoProtocolGuid,
                        NULL,
                        &HandleCount,
                        &Handles
                        )))
  {
    return EFI_NOT_FOUND;
  }

  for (Index = 0; (Index < HandleCount) && (*Count < MaxDisks); Index++) {
    EFI_BLOCK_IO_PROTOCOL  *BlockIo;
    INSTALL_DISK           *Disk;

    BlockIo = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo)) ||
        (BlockIo == NULL) || (BlockIo->Media == NULL))
    {
      continue;
    }

    //
    // Whole disks only: a partition's block device sets LogicalPartition.
    //
    if (BlockIo->Media->LogicalPartition || !BlockIo->Media->MediaPresent) {
      continue;
    }

    Disk = &Disks[*Count];
    ZeroMem (Disk, sizeof (*Disk));
    Disk->Handle    = Handles[Index];
    Disk->BlockIo   = BlockIo;
    Disk->BlockSize = BlockIo->Media->BlockSize;
    Disk->Bytes     = MultU64x64 ((UINT64)BlockIo->Media->LastBlock + 1, Disk->BlockSize);
    Disk->ReadOnly  = BlockIo->Media->ReadOnly;

    //
    // Can the firmware itself start a boot loader from this disk?  Asked of the
    // device path before anything is read from the medium, and reported (never
    // enforced) by the screen: the install is allowed on any installable disk.
    //
    Disk->BootClass = InstallBootClassifyDevicePath (
                        DevicePathFromHandle (Disk->Handle),
                        Disk->BootEvidence,
                        sizeof (Disk->BootEvidence)
                        );
    InstallProducerName (Disk, Disk->Producer, sizeof (Disk->Producer));

    NameFromDevicePath (Disk, *Count);
    AnalyseDisk (Disk);
    (*Count)++;
  }

  FreePool (Handles);
  return EFI_SUCCESS;
}

EFI_STATUS
InstallRescan (
  IN OUT INSTALL_DISK  *Disk
  )
{
  AnalyseDisk (Disk);
  return EFI_SUCCESS;
}

//
// ---------------------------------------------------------------------------
// File transfer.
// ---------------------------------------------------------------------------
//

STATIC
EFI_STATUS
CreateDirectory (
  IN EFI_FILE_PROTOCOL  *Root,
  IN CONST CHAR16       *Path
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *Directory;

  Directory = NULL;
  Status    = Root->Open (Root, &Directory, (CHAR16 *)Path, EFI_FILE_MODE_READ, 0);
  if (!EFI_ERROR (Status) && (Directory != NULL)) {
    Directory->Close (Directory);
    return EFI_SUCCESS;
  }

  Directory = NULL;
  Status    = Root->Open (
                       Root,
                       &Directory,
                       (CHAR16 *)Path,
                       EFI_FILE_MODE_CREATE | EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE,
                       EFI_FILE_DIRECTORY
                       );
  if (EFI_ERROR (Status) || (Directory == NULL)) {
    return EFI_DEVICE_ERROR;
  }

  Directory->Close (Directory);
  return EFI_SUCCESS;
}

/**
  The CRC32 of a whole file and its size, or EFI_NOT_FOUND.
  A change detector: the installer's proof is the read-back plus the re-scan,
  and a digest that collides on two different files of the same size would
  still have to pass the ESP's own re-parse.
**/
STATIC
EFI_STATUS
FileDigest (
  IN  EFI_FILE_PROTOCOL  *Root,
  IN  CONST CHAR16       *Path,
  OUT UINT32             *Digest,
  OUT UINT64             *Size
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *File;
  UINTN              Read;
  UINT32             Hash;
  EFI_FILE_INFO      *Info;
  UINT8              Buffer[sizeof (EFI_FILE_INFO) + 256];
  UINTN              BufferSize;

  *Digest = 0;
  *Size   = 0;
  File    = NULL;

  Status = Root->Open (Root, &File, (CHAR16 *)Path, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status) || (File == NULL)) {
    return EFI_NOT_FOUND;
  }

  Info       = (EFI_FILE_INFO *)Buffer;
  BufferSize = sizeof (Buffer);
  if (!EFI_ERROR (File->GetInfo (File, &gEfiFileInfoGuid, &BufferSize, Buffer))) {
    if ((Info->Attribute & EFI_FILE_DIRECTORY) != 0) {
      File->Close (File);
      return EFI_NOT_FOUND;
    }

    *Size = Info->FileSize;
  }

  if (EFI_ERROR (File->SetPosition (File, 0))) {
    File->Close (File);
    return EFI_DEVICE_ERROR;
  }

  Hash = 0;
  for ( ; ; ) {
    Read   = sizeof (mChunk);
    Status = File->Read (File, &Read, mChunk);
    if (EFI_ERROR (Status)) {
      File->Close (File);
      return Status;
    }

    if (Read == 0) {
      break;
    }

    //
    // Mix each chunk's CRC32 into a running value.  This is a change detector,
    // not a cryptographic digest: two files that differ in size are already
    // rejected, and a collision would still have to survive the ESP re-parse
    // and the raw read-back of the structures that matter.
    //
    Hash ^= (UINT32)CalculateCrc32 (mChunk, Read);
    Hash  = (Hash << 5) | (Hash >> 27);
  }

  *Digest = Hash;
  File->Close (File);
  return EFI_SUCCESS;
}

/**
  The digest of one of the three executable source files, computed at most once
  for a given source volume.  TRUE when the source has the file, FALSE when it
  does not (or cannot be read).
**/
STATIC
BOOLEAN
SourceFileDigest (
  IN  EFI_HANDLE         Source,
  IN  EFI_FILE_PROTOCOL  *SourceRoot,
  IN  UINTN              Index,
  OUT UINT32             *Digest,
  OUT UINT64             *Size,
  OUT BOOLEAN            *Cached
  )
{
  if (mSourceDigests.Volume != Source) {
    ZeroMem (&mSourceDigests, sizeof (mSourceDigests));
    mSourceDigests.Volume = Source;
  }

  *Cached = mSourceDigests.Valid[Index];
  if (!mSourceDigests.Valid[Index]) {
    if (EFI_ERROR (
          FileDigest (
            SourceRoot,
            mFileSpecs[Index].Name,
            &mSourceDigests.Digest[Index],
            &mSourceDigests.Size[Index]
            )
          ))
    {
      return FALSE;
    }

    mSourceDigests.Valid[Index] = TRUE;
    *Cached                     = FALSE;
  }

  *Digest = mSourceDigests.Digest[Index];
  *Size   = mSourceDigests.Size[Index];
  return TRUE;
}

/**
  Compare the ESP's files against the volume this boot manager was loaded from
  - the same source install/repair copies from.  Read-only.

  The three executable files (\EFILDR20, \Sse42HvDxe.efi,
  \EFI\BOOT\BOOTX64.EFI) are compared by size AND digest: that is what makes a
  Windows feature update or a boot-repair tool replacing BOOTX64.EFI visible.
  \EFIVAR.BIN is compared by size only (exactly 16 KiB): it is DUET's live
  variable store, its contents change whenever DUET flushes variables through
  the FAT driver, and install/repair deliberately never rewrites it.

  When the source volume IS this ESP (the menu was booted from the disk being
  checked) there is no independent copy to compare against: SameSourceVolume is
  set and the caller reports the caveat instead of pretending to have checked.
**/
STATIC
VOID
CompareEspContents (
  IN OUT INSTALL_DISK  *Disk
  )
{
  EFI_HANDLE                       Source;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *SourceFs;
  EFI_FILE_PROTOCOL                *SourceRoot;
  EFI_FILE_PROTOCOL                *DestRoot;
  BOOLEAN                          Ok[4];
  BOOLEAN                          AllCompared;
  UINTN                            Index;

  ZeroMem (Ok, sizeof (Ok));
  Disk->LoaderOk         = FALSE;
  Disk->NvStoreOk        = FALSE;
  Disk->DriverOk         = FALSE;
  Disk->MenuOk           = FALSE;
  Disk->FilesDiffer      = FALSE;
  Disk->ContentsCompared = FALSE;
  Disk->SameSourceVolume = FALSE;
  Disk->CompareBytes     = 0;

  Disk->NvStoreOk = (BOOLEAN)(Disk->HaveNvStore &&
                              (Disk->NvStoreBytes == INSTALL_NV_STORE_BYTES));
  if (!Disk->NvStoreOk) {
    Disk->FilesDiffer = TRUE;
  }

  if (!Disk->HaveLoader || !Disk->HaveNvStore || !Disk->HaveDriver || !Disk->HaveMenu) {
    return;                             // a missing file is its own verdict
  }

  if (EFI_ERROR (FindSourceVolume (Disk, &Source)) || (Source == NULL)) {
    return;
  }

  if (Source == Disk->EspVolumeHandle) {
    Disk->SameSourceVolume = TRUE;
    return;
  }

  SourceFs   = NULL;
  SourceRoot = NULL;
  DestRoot   = NULL;
  if (EFI_ERROR (gBS->HandleProtocol (Source, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&SourceFs)) ||
      (SourceFs == NULL) ||
      EFI_ERROR (SourceFs->OpenVolume (SourceFs, &SourceRoot)) ||
      (SourceRoot == NULL))
  {
    return;
  }

  if (EFI_ERROR (OpenRoot (Disk, &DestRoot)) || (DestRoot == NULL)) {
    SourceRoot->Close (SourceRoot);
    return;
  }

  AllCompared = TRUE;
  for (Index = 1; Index < ARRAY_SIZE (mFileSpecs); Index++) {
    UINT32   SourceDigest;
    UINT32   DestDigest;
    UINT64   SourceSize;
    UINT64   DestSize;
    BOOLEAN  Cached;

    if (!SourceFileDigest (Source, SourceRoot, Index, &SourceDigest, &SourceSize, &Cached)) {
      AllCompared = FALSE;
      continue;
    }

    if (!Cached) {
      Disk->CompareBytes += SourceSize;
    }

    if (EFI_ERROR (FileDigest (DestRoot, mFileSpecs[Index].Name, &DestDigest, &DestSize))) {
      Disk->FilesDiffer = TRUE;         // present but unreadable: not this build's
      AllCompared       = FALSE;
      continue;
    }

    Disk->CompareBytes += DestSize;
    if ((DestSize == SourceSize) && (DestDigest == SourceDigest)) {
      Ok[Index] = TRUE;
    } else {
      Disk->FilesDiffer = TRUE;
    }
  }

  Disk->LoaderOk         = Ok[1];
  Disk->DriverOk         = Ok[2];
  Disk->MenuOk           = Ok[3];
  Disk->ContentsCompared = AllCompared;

  SourceRoot->Close (SourceRoot);
  DestRoot->Close (DestRoot);
}

/**
  Open a volume's root by handle; NULL when the volume has no file system.
**/
STATIC
EFI_FILE_PROTOCOL *
RootOf (
  IN EFI_HANDLE  Volume
  )
{
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *SimpleFs;
  EFI_FILE_PROTOCOL                *Root;

  SimpleFs = NULL;
  Root     = NULL;

  if (Volume == NULL) {
    return NULL;
  }

  if (EFI_ERROR (gBS->HandleProtocol (Volume, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&SimpleFs)) ||
      (SimpleFs == NULL) ||
      EFI_ERROR (SimpleFs->OpenVolume (SimpleFs, &Root)) ||
      (Root == NULL))
  {
    return NULL;
  }

  return Root;
}

BOOLEAN
InstallVolumeChainBypassed (
  IN  EFI_HANDLE    Volume,
  IN  EFI_HANDLE    ReferenceVolume,
  IN  CONST CHAR16  *ReferencePath,
  OUT CHAR8         *Detail  OPTIONAL,
  IN  UINTN         DetailSize
  )
{
  EFI_FILE_PROTOCOL  *Root;
  EFI_FILE_PROTOCOL  *ReferenceRoot;
  UINT32             ReferenceDigest;
  UINT64             ReferenceSize;
  UINT32             Digest;
  UINT64             Size;
  BOOLEAN            Bypassed;

  Bypassed = FALSE;

  if (Detail != NULL) {
    Detail[0] = '\0';
  }

  if ((ReferencePath == NULL) || (ReferenceVolume == NULL)) {
    return FALSE;
  }

  Root = RootOf (Volume);
  if (Root == NULL) {
    return FALSE;
  }

  //
  // The signature of "this disk was installed by this feature": every file of
  // the legacy chain is there.  One missing file is its own verdict (ESP files
  // missing), not a bypass: nothing replaced the loader, it is gone.
  //
  if (!EspFileExists (Root, INSTALL_LOADER_NAME, NULL) ||
      !EspFileExists (Root, INSTALL_NVSTORE_NAME, NULL) ||
      !EspFileExists (Root, INSTALL_DRIVER_NAME, NULL) ||
      !EspFileExists (Root, INSTALL_MENU_NAME, NULL))
  {
    Root->Close (Root);
    return FALSE;
  }

  ReferenceRoot = RootOf (ReferenceVolume);
  if (ReferenceRoot == NULL) {
    Root->Close (Root);
    return FALSE;
  }

  if (!EFI_ERROR (FileDigest (ReferenceRoot, ReferencePath, &ReferenceDigest, &ReferenceSize)) &&
      !EFI_ERROR (FileDigest (Root, INSTALL_MENU_NAME, &Digest, &Size)))
  {
    if ((Size != ReferenceSize) || (Digest != ReferenceDigest)) {
      Bypassed = TRUE;
      if (Detail != NULL) {
        if (Size != ReferenceSize) {
          AsciiSPrint (
            Detail,
            DetailSize,
            "\\EFI\\BOOT\\BOOTX64.EFI was replaced: size %ld, this build's is %ld",
            Size,
            ReferenceSize
            );
        } else {
          AsciiSPrint (
            Detail,
            DetailSize,
            "\\EFI\\BOOT\\BOOTX64.EFI was replaced: same size (%ld bytes), digest differs",
            Size
            );
        }
      }
    }
  }

  ReferenceRoot->Close (ReferenceRoot);
  Root->Close (Root);
  return Bypassed;
}

/**
  The CPU's TSC ticks per millisecond, from CPUID.16H (base MHz) or
  CPUID.15H (crystal * EBX/EAX).  When the CPU model does not enumerate either
  (a Core 2 does not), measure it once against a 10 ms gBS->Stall: the PIT is
  accurate to well under the 1% that matters for a cost line.  Only used to
  make the verify-cost log line human-readable; the tick count itself is always
  logged.
**/
STATIC
UINT64
InstallTscTicksPerMs (
  VOID
  )
{
  UINT32  Eax;
  UINT32  Ebx;
  UINT32  Ecx;
  UINT32  Edx;
  UINT64  Hz;
  UINT64  Start;
  UINT64  Elapsed;

  AsmCpuid (0x16, &Eax, &Ebx, &Ecx, &Edx);
  if ((Eax >= 100) && (Eax <= 100000)) {
    return (UINT64)Eax * 1000;
  }

  Hz = 0;
  AsmCpuid (0x15, &Eax, &Ebx, &Ecx, &Edx);
  if ((Eax != 0) && (Ebx != 0) && (Ecx != 0)) {
    Hz = (UINT64)Ecx * (UINT64)Ebx / (UINT64)Eax;
  }

  if ((Hz >= 100000000ULL) && (Hz <= 10000000000ULL)) {
    return Hz / 1000;
  }

  //
  // No enumeration: measure.  10 ms is long enough that the PIT granularity
  // is noise and short enough that a verify does not notice it.
  //
  Start = AsmReadTsc ();
  gBS->Stall (10 * 1000);
  Elapsed = AsmReadTsc () - Start;
  if (Elapsed == 0) {
    return 0;
  }

  return Elapsed / 10;
}

STATIC
UINT32
InstallTscToMs (
  IN UINT64  Ticks
  )
{
  UINT64  TicksPerMs;

  TicksPerMs = InstallTscTicksPerMs ();
  if (TicksPerMs == 0) {
    return 0;
  }

  if (Ticks / TicksPerMs > 0xFFFFFFFFULL) {
    return 0xFFFFFFFFu;
  }

  return (UINT32)(Ticks / TicksPerMs);
}

STATIC
EFI_STATUS
WriteFile (
  IN EFI_FILE_PROTOCOL  *Root,
  IN CONST CHAR16       *Path,
  IN CONST UINT8        *Data,
  IN UINTN              Size
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *File;

  File   = NULL;
  Status = Root->Open (
                   Root,
                   &File,
                   (CHAR16 *)Path,
                   EFI_FILE_MODE_CREATE | EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE,
                   0
                   );
  if (EFI_ERROR (Status) || (File == NULL)) {
    return EFI_DEVICE_ERROR;
  }

  if (EFI_ERROR (File->SetPosition (File, 0)) ||
      EFI_ERROR (File->Write (File, &Size, (VOID *)(UINTN)Data)) ||
      EFI_ERROR (File->Flush (File)))
  {
    File->Close (File);
    return EFI_DEVICE_ERROR;
  }

  File->Close (File);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
DeleteFile (
  IN EFI_FILE_PROTOCOL  *Root,
  IN CONST CHAR16       *Path
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *File;

  File   = NULL;
  Status = Root->Open (Root, &File, (CHAR16 *)Path, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
  if (EFI_ERROR (Status) || (File == NULL)) {
    return EFI_NOT_FOUND;
  }

  return File->Delete (File);
}

STATIC
EFI_STATUS
CopyFile (
  IN EFI_FILE_PROTOCOL  *FromRoot,
  IN CONST CHAR16       *FromPath,
  IN EFI_FILE_PROTOCOL  *ToRoot,
  IN CONST CHAR16       *ToPath
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *From;
  EFI_FILE_PROTOCOL  *To;
  UINTN              Read;

  From = NULL;
  To   = NULL;

  Status = FromRoot->Open (FromRoot, &From, (CHAR16 *)FromPath, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status) || (From == NULL)) {
    return EFI_NOT_FOUND;
  }

  Status = ToRoot->Open (
                      ToRoot,
                      &To,
                      (CHAR16 *)ToPath,
                      EFI_FILE_MODE_CREATE | EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE,
                      0
                      );
  if (EFI_ERROR (Status) || (To == NULL)) {
    From->Close (From);
    return EFI_DEVICE_ERROR;
  }

  if (EFI_ERROR (From->SetPosition (From, 0)) || EFI_ERROR (To->SetPosition (To, 0))) {
    Status = EFI_DEVICE_ERROR;
    goto Done;
  }

  for ( ; ; ) {
    Read   = sizeof (mChunk);
    Status = From->Read (From, &Read, mChunk);
    if (EFI_ERROR (Status)) {
      goto Done;
    }

    if (Read == 0) {
      break;
    }

    if (EFI_ERROR (To->Write (To, &Read, mChunk))) {
      Status = EFI_DEVICE_ERROR;
      goto Done;
    }
  }

  Status = To->Flush (To);

Done:
  From->Close (From);
  To->Close (To);
  return Status;
}

/**
  The empty DUET NV store: a VARIABLE_STORE_HEADER followed by 0xFF.  These are
  the bytes hw/release/mk_bootusb.py writes, so a disk this feature installs to
  has the same store the shipped image has.

  The file is written once, in 4 KiB chunks at explicit positions: creating it
  in one 16 KiB write would need a 16 KiB buffer for no reason, and appending
  through a fresh open would let the FAT driver place the chunks wherever it
  likes.
**/
STATIC
EFI_STATUS
CreateNvStore (
  IN EFI_FILE_PROTOCOL  *Root,
  IN CONST CHAR16       *Path
  )
{
  STATIC CONST UINT8  Guid[16] = {
    0x16, 0x36, 0xCF, 0xDD, 0x75, 0x32, 0x64, 0x41,
    0x98, 0xB6, 0xFE, 0x85, 0x70, 0x7F, 0xFE, 0x7D
  };

  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *File;
  UINTN              Offset;
  UINTN              Bytes;

  File   = NULL;
  Status = Root->Open (
                   Root,
                   &File,
                   (CHAR16 *)Path,
                   EFI_FILE_MODE_CREATE | EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE,
                   0
                   );
  if (EFI_ERROR (Status) || (File == NULL)) {
    return EFI_DEVICE_ERROR;
  }

  for (Offset = 0; Offset < INSTALL_NV_STORE_BYTES; Offset += sizeof (mChunk)) {
    Bytes = sizeof (mChunk);
    if (Offset + Bytes > INSTALL_NV_STORE_BYTES) {
      Bytes = INSTALL_NV_STORE_BYTES - Offset;
    }

    SetMem (mChunk, Bytes, 0xFF);
    if (Offset == 0) {
      CopyMem (mChunk, Guid, sizeof (Guid));
      WriteU32 (mChunk + 16, INSTALL_NV_STORE_BYTES);
      mChunk[20] = 0x5A;                // formatted
      mChunk[21] = 0xFE;                // healthy
      mChunk[22] = 0;
      mChunk[23] = 0;
      WriteU32 (mChunk + 24, 0);
    }

    if (EFI_ERROR (File->SetPosition (File, Offset)) ||
        EFI_ERROR (File->Write (File, &Bytes, mChunk)))
    {
      File->Close (File);
      return EFI_DEVICE_ERROR;
    }
  }

  Status = File->Flush (File);
  File->Close (File);
  return Status;
}

STATIC
EFI_STATUS
FindSourceVolume (
  IN  INSTALL_DISK  *Disk,
  OUT EFI_HANDLE    *VolumeHandle
  )
{
  EFI_HANDLE  *Handles;
  UINTN       Count;
  UINTN       Index;

  *VolumeHandle = NULL;

  if (mSelfVolume != NULL) {
    *VolumeHandle = mSelfVolume;
    return EFI_SUCCESS;
  }

  Handles = NULL;
  Count   = 0;
  if (EFI_ERROR (gBS->LocateHandleBuffer (
                        ByProtocol,
                        &gEfiSimpleFileSystemProtocolGuid,
                        NULL,
                        &Count,
                        &Handles
                        )))
  {
    return EFI_NOT_FOUND;
  }

  for (Index = 0; Index < Count; Index++) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *SimpleFs;
    EFI_FILE_PROTOCOL                *Root;

    if (Handles[Index] == Disk->EspVolumeHandle) {
      continue;                        // never copy a file onto itself
    }

    SimpleFs = NULL;
    Root     = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&SimpleFs)) ||
        (SimpleFs == NULL) ||
        EFI_ERROR (SimpleFs->OpenVolume (SimpleFs, &Root)) || (Root == NULL))
    {
      continue;
    }

    if (EspFileExists (Root, INSTALL_LOADER_NAME, NULL) &&
        EspFileExists (Root, INSTALL_DRIVER_NAME, NULL))
    {
      *VolumeHandle = Handles[Index];
      Root->Close (Root);
      FreePool (Handles);
      return EFI_SUCCESS;
    }

    Root->Close (Root);
  }

  FreePool (Handles);
  return EFI_NOT_FOUND;
}

//
// ---------------------------------------------------------------------------
// The destructive path.
// ---------------------------------------------------------------------------
//

/**
  Back up the bytes the install is about to change.  Every backup file is
  written ONCE: running repair again must not overwrite the original with the
  already-installed bytes, which is the one way an "idempotent" installer
  silently destroys the thing it promised to keep.
**/
STATIC
EFI_STATUS
BackupBeforeWrite (
  IN  INSTALL_DISK      *Disk,
  IN  EFI_FILE_PROTOCOL *Root,
  OUT INSTALL_RESULT    *Result
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *File;
  UINTN              Sector;
  UINTN              Index;

  (VOID)CreateDirectory (Root, INSTALL_DIR);
  (VOID)CreateDirectory (Root, INSTALL_BACKUP_DIR);
  (VOID)CreateDirectory (Root, INSTALL_BACKUP_FILES);

  if (!EspFileExists (Root, INSTALL_BACKUP_SECTORS_FILE, NULL)) {
    File   = NULL;
    Status = Root->Open (
                     Root,
                     &File,
                     INSTALL_BACKUP_SECTORS_FILE,
                     EFI_FILE_MODE_CREATE | EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE,
                     0
                     );
    if (EFI_ERROR (Status) || (File == NULL)) {
      Reason (Disk, "cannot create \\SSE42HV\\backup\\sector0-33.bin");
      return EFI_DEVICE_ERROR;
    }

    for (Sector = 0; Sector < INSTALL_BACKUP_SECTORS;
         Sector += sizeof (mChunk) / INSTALL_SECTOR)
    {
      UINTN  ChunkSectors;
      UINTN  Bytes;

      ChunkSectors = sizeof (mChunk) / INSTALL_SECTOR;
      if (Sector + ChunkSectors > INSTALL_BACKUP_SECTORS) {
        ChunkSectors = INSTALL_BACKUP_SECTORS - Sector;
      }

      Bytes  = ChunkSectors * INSTALL_SECTOR;
      Status = ReadSectors (Disk, Sector, Bytes, mChunk);
      if (EFI_ERROR (Status)) {
        File->Close (File);
        Reason (Disk, "cannot read sectors %d..%d for the backup (%r)",
                Sector, Sector + ChunkSectors - 1, Status);
        return Status;
      }

      if (EFI_ERROR (File->Write (File, &Bytes, mChunk))) {
        File->Close (File);
        Reason (Disk, "cannot write the sector backup");
        return EFI_DEVICE_ERROR;
      }
    }

    File->Flush (File);
    File->Close (File);
    Result->BackupWritten = TRUE;
  }

  if (!EspFileExists (Root, INSTALL_BACKUP_VBR_FILE, NULL)) {
    Status = ReadSectors (Disk, Disk->EspFirstLba, INSTALL_SECTOR, mSector2);
    if (!EFI_ERROR (Status)) {
      if (EFI_ERROR (WriteFile (Root, INSTALL_BACKUP_VBR_FILE, mSector2, INSTALL_SECTOR))) {
        Reason (Disk, "cannot write the ESP boot-sector backup");
        return EFI_DEVICE_ERROR;
      }

      Result->BackupWritten = TRUE;
    }
  }

  //
  // Every file that will be replaced, taken from the volume this build booted
  // from: the only copy that exists before the install.
  //
  for (Index = 1; Index < ARRAY_SIZE (mFileSpecs); Index++) {
    EFI_HANDLE                       Source;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *SourceFs;
    EFI_FILE_PROTOCOL                *SourceRoot;

    if (EspFileExists (Root, mFileSpecs[Index].BackupName, NULL)) {
      continue;
    }

    if (EFI_ERROR (FindSourceVolume (Disk, &Source)) || (Source == NULL)) {
      continue;
    }

    SourceFs   = NULL;
    SourceRoot = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Source, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&SourceFs)) ||
        (SourceFs == NULL) ||
        EFI_ERROR (SourceFs->OpenVolume (SourceFs, &SourceRoot)) || (SourceRoot == NULL))
    {
      continue;
    }

    if (EspFileExists (Root, mFileSpecs[Index].Name, NULL) &&
        !EFI_ERROR (CopyFile (SourceRoot, mFileSpecs[Index].Name, Root, mFileSpecs[Index].BackupName)))
    {
      Result->FilesBackedUp++;
    }

    SourceRoot->Close (SourceRoot);
  }

  return EFI_SUCCESS;
}

/**
  Write stage 1 into bytes 0..445 of LBA 0: read-modify-write, then read back
  and compare both halves - the code area must be ours and bytes 446..511 must
  be byte-identical to what they were.
**/
STATIC
EFI_STATUS
WriteStage1 (
  IN  INSTALL_DISK   *Disk,
  OUT INSTALL_RESULT *Result
  )
{
  EFI_STATUS  Status;

  Status = ReadSectors (Disk, 0, INSTALL_SECTOR, mSector);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (CompareMem (mSector, mSse42HvStage1, INSTALL_CODE_AREA) == 0) {
    return EFI_SUCCESS;                 // already installed: idempotent no-op
  }

  CopyMem (mSector, mSse42HvStage1, INSTALL_CODE_AREA);
  CopyMem (mSector2 + INSTALL_CODE_AREA,
           mSector + INSTALL_CODE_AREA,
           INSTALL_SECTOR - INSTALL_CODE_AREA);

  Status = WriteSectors (Disk, 0, INSTALL_SECTOR, mSector);
  if (EFI_ERROR (Status)) {
    Reason (Disk, "writing sector 0 failed (%r)", Status);
    return Status;
  }

  Result->Stage1Written = TRUE;

  Status = ReadSectors (Disk, 0, INSTALL_SECTOR, mSector);
  if (EFI_ERROR (Status)) {
    Reason (Disk, "reading sector 0 back failed (%r)", Status);
    return Status;
  }

  if (CompareMem (mSector, mSse42HvStage1, INSTALL_CODE_AREA) != 0) {
    Reason (Disk, "READ-BACK MISMATCH: stage 1 did not land in bytes 0..445");
    return EFI_DEVICE_ERROR;
  }

  if (CompareMem (mSector + INSTALL_CODE_AREA,
                  mSector2 + INSTALL_CODE_AREA,
                  INSTALL_SECTOR - INSTALL_CODE_AREA) != 0)
  {
    Reason (Disk, "READ-BACK MISMATCH: bytes 446..511 changed");
    return EFI_SECURITY_VIOLATION;
  }

  return EFI_SUCCESS;
}

/**
  Write DUET's FAT32 boot sector into the ESP's sector 0, with this ESP's own
  BPB and a forced BPB_HiddSec.  Forcing it is not cosmetic: the boot sector
  adds it to every LBA, and a partition created by a tool that left it zero
  would read the wrong sectors and fail silently.
**/
STATIC
EFI_STATUS
WriteEspVbr (
  IN  INSTALL_DISK   *Disk,
  OUT INSTALL_RESULT *Result
  )
{
  EFI_STATUS  Status;
  UINT8       Vbr[INSTALL_SECTOR];
  UINTN       Index;

  Status = ReadSectors (Disk, Disk->EspFirstLba, INSTALL_SECTOR, mSector);
  if (EFI_ERROR (Status)) {
    Reason (Disk, "cannot read the ESP boot sector (%r)", Status);
    return Status;
  }

  ExpectedEspVbr (Disk, mSector, Vbr);
  if (CompareMem (Vbr, mSector, INSTALL_SECTOR) == 0) {
    return EFI_SUCCESS;                 // already this build's boot sector
  }

  Status = WriteSectors (Disk, Disk->EspFirstLba, INSTALL_SECTOR, Vbr);
  if (EFI_ERROR (Status)) {
    Reason (Disk, "writing the ESP boot sector failed (%r)", Status);
    return Status;
  }

  Result->VbrWritten = TRUE;

  Status = ReadSectors (Disk, Disk->EspFirstLba, INSTALL_SECTOR, mSector);
  if (EFI_ERROR (Status)) {
    Reason (Disk, "reading the ESP boot sector back failed (%r)", Status);
    return Status;
  }

  for (Index = 0; Index < INSTALL_SECTOR; Index++) {
    if (mSector[Index] != Vbr[Index]) {
      Reason (Disk, "READ-BACK MISMATCH: the ESP boot sector byte %d differs", Index);
      return EFI_DEVICE_ERROR;
    }
  }

  return EFI_SUCCESS;
}

/**
  Write (or refresh) the four boot files and verify each one by reading it back.

  The NV store is the exception: it is created only when absent and never
  rewritten, because its cluster chain is what the driver's runtime flush walks
  and re-creating it on every repair would move it.
**/
STATIC
EFI_STATUS
WriteEspFiles (
  IN  INSTALL_DISK      *Disk,
  IN  EFI_FILE_PROTOCOL *Root,
  OUT INSTALL_RESULT    *Result
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       Source;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *SourceFs;
  EFI_FILE_PROTOCOL                *SourceRoot;
  UINTN                            Index;
  UINT64                           StoreSize;

  Source     = NULL;
  SourceFs   = NULL;
  SourceRoot = NULL;

  if (EFI_ERROR (FindSourceVolume (Disk, &Source)) || (Source == NULL)) {
    Reason (Disk, "cannot find the files to install (no volume carries \\EFILDR20)");
    return EFI_NOT_FOUND;
  }

  if (EFI_ERROR (gBS->HandleProtocol (Source, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&SourceFs)) ||
      (SourceFs == NULL) ||
      EFI_ERROR (SourceFs->OpenVolume (SourceFs, &SourceRoot)) || (SourceRoot == NULL))
  {
    return EFI_NOT_FOUND;
  }

  (VOID)CreateDirectory (Root, L"\\EFI");
  (VOID)CreateDirectory (Root, L"\\EFI\\BOOT");

  for (Index = 0; Index < ARRAY_SIZE (mFileSpecs); Index++) {
    UINT32  SourceDigest;
    UINT32  DestDigest;
    UINT64  SourceSize;
    UINT64  DestSize;

    if (Index == 0) {
      if (EspFileExists (Root, mFileSpecs[0].Name, &StoreSize)) {
        if (StoreSize != INSTALL_NV_STORE_BYTES) {
          Reason (
            Disk,
            "\\EFIVAR.BIN is %ld bytes, expected %d: refusing to replace the NV store "
            "(its cluster chain belongs to the running firmware)",
            StoreSize, INSTALL_NV_STORE_BYTES
            );
          SourceRoot->Close (SourceRoot);
          return EFI_VOLUME_CORRUPTED;
        }

        Result->FilesUnchanged++;
        continue;
      }

      Status = CreateNvStore (Root, mFileSpecs[0].Name);
      if (EFI_ERROR (Status)) {
        Reason (Disk, "cannot create \\EFIVAR.BIN (%r)", Status);
        SourceRoot->Close (SourceRoot);
        return Status;
      }

      Result->FilesWritten++;
      continue;
    }

    if (EFI_ERROR (FileDigest (SourceRoot, mFileSpecs[Index].Name, &SourceDigest, &SourceSize))) {
      Reason (Disk, "the running volume has no %s to install", mFileSpecs[Index].Name);
      SourceRoot->Close (SourceRoot);
      return EFI_NOT_FOUND;
    }

    if (!EFI_ERROR (FileDigest (Root, mFileSpecs[Index].Name, &DestDigest, &DestSize)) &&
        (DestSize == SourceSize) && (DestDigest == SourceDigest))
    {
      Result->FilesUnchanged++;
      continue;
    }

    (VOID)DeleteFile (Root, mFileSpecs[Index].Name);
    Status = CopyFile (SourceRoot, mFileSpecs[Index].Name, Root, mFileSpecs[Index].Name);
    if (EFI_ERROR (Status)) {
      Reason (Disk, "copying %s to the ESP failed (%r)", mFileSpecs[Index].Name, Status);
      SourceRoot->Close (SourceRoot);
      return Status;
    }

    if (EFI_ERROR (FileDigest (Root, mFileSpecs[Index].Name, &DestDigest, &DestSize)) ||
        (DestSize != SourceSize) || (DestDigest != SourceDigest))
    {
      Reason (Disk, "READ-BACK MISMATCH: %s (%ld vs %ld bytes)",
              mFileSpecs[Index].Name, DestSize, SourceSize);
      SourceRoot->Close (SourceRoot);
      return EFI_DEVICE_ERROR;
    }

    Result->FilesWritten++;
  }

  SourceRoot->Close (SourceRoot);

  //
  // The NV store's size is part of the boot contract: bs32 requires the entry
  // and DUET formats a 16 KiB store.  Read it back once, from the file system.
  //
  if (EspFileExists (Root, mFileSpecs[0].Name, &StoreSize) && (StoreSize != INSTALL_NV_STORE_BYTES)) {
    Reason (Disk, "READ-BACK MISMATCH: \\EFIVAR.BIN is %ld bytes after the write", StoreSize);
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

/**
  Re-read the ESP's root directory from the RAW block device and require both
  8.3 entries bs32 looks for inside the cluster it scans.
**/
STATIC
BOOLEAN
RootWindowHasBothEntries (
  IN INSTALL_DISK  *Disk
  )
{
  EFI_STATUS  Status;
  UINT32      Reserved;
  UINT32      NumFats;
  UINT32      FatSz32;
  UINT32      RootClus;
  UINT32      SecPerClus;
  UINT64      RootLba;
  UINTN       Window;
  UINTN       Offset;
  BOOLEAN     Loader;
  BOOLEAN     NvStore;

  Status = ReadSectors (Disk, Disk->EspFirstLba, INSTALL_SECTOR, mSector);
  if (EFI_ERROR (Status)) {
    return FALSE;
  }

  Reserved   = ReadU16 (mSector + BPB_OFF_RESERVED);
  NumFats    = mSector[BPB_OFF_NUM_FATS];
  FatSz32    = ReadU32 (mSector + BPB_OFF_FAT_SIZE_32);
  RootClus   = ReadU32 (mSector + BPB_OFF_ROOT_CLUS);
  SecPerClus = mSector[BPB_OFF_SEC_PER_CLUS];
  if ((FatSz32 == 0) || (SecPerClus == 0)) {
    return FALSE;
  }

  RootLba = Disk->EspFirstLba + Reserved + (UINT64)NumFats * FatSz32
            + ((UINT64)RootClus - 2) * SecPerClus;
  Window  = SecPerClus * INSTALL_SECTOR;
  if (Window > sizeof (mChunk)) {
    Window = sizeof (mChunk);
  }

  if (EFI_ERROR (ReadSectors (Disk, RootLba, Window, mChunk))) {
    return FALSE;
  }

  Loader  = FALSE;
  NvStore = FALSE;
  for (Offset = 0; Offset + 32 <= Window; Offset += 32) {
    if (mChunk[Offset] == 0x00) {
      break;
    }

    if ((mChunk[Offset] == 0xE5) || ((mChunk[Offset + 11] & 0x3F) == 0x0F)) {
      continue;
    }

    if (CompareMem (mChunk + Offset, "EFILDR20   ", 11) == 0) {
      Loader = TRUE;
    }

    if (CompareMem (mChunk + Offset, "EFIVAR  BIN", 11) == 0) {
      NvStore = TRUE;
    }
  }

  return (BOOLEAN)(Loader && NvStore);
}

/**
  Record, on the target ESP, that the advisory was shown and the user chose to
  continue.  This is a note, never a second safety gate: a failure to write it
  does not fail the install (the install itself was verified), it only means the
  choice is not readable later.
**/
STATIC
EFI_STATUS
WriteNonBootableRecord (
  IN  INSTALL_DISK   *Disk,
  IN  EFI_FILE_PROTOCOL  *Root
  )
{
  CHAR8   Text[1024];
  UINTN   Length;

  Length = AsciiSPrint (
             Text,
             sizeof (Text),
             "Sse42Hv install record - non-bootable target\r\n"
             "=============================================\r\n"
             "\r\n"
             "This stage 1 was installed on a disk the firmware of this machine cannot\r\n"
             "start: an NVMe disk.  The firmware has no NVMe driver, so it never sees\r\n"
             "this disk and never executes the boot loader written into its LBA 0.\r\n"
             "\r\n"
             "The user was shown, before the write, the advisory below and chose to\r\n"
             "continue anyway.  The install is therefore complete and verified, and\r\n"
             "this disk is a valid SYSTEM/PAYLOAD location.\r\n"
             "\r\n"
             "Advisory shown:\r\n"
             "  %a\r\n"
             "\r\n"
             "Evidence: %a\r\n"
             "Producing driver: %a\r\n"
             "\r\n"
             "To start this system, keep (or install) stage 1 on a disk the firmware can\r\n"
             "start - an IDE/SATA/USB disk, marked 'boot' on the install screen - and let\r\n"
             "that boot manager start the system from this NVMe disk.  That is the\r\n"
             "two-stage arrangement this advisory recommends.\r\n",
             InstallAdvisoryText (),
             Disk->BootEvidence,
             Disk->Producer
             );

  if (Length >= sizeof (Text)) {
    return EFI_BUFFER_TOO_SMALL;
  }

  return WriteFile (Root, INSTALL_NONBOOTABLE_RECORD, (CONST UINT8 *)Text, Length);
}

EFI_STATUS
InstallApply (
  IN OUT INSTALL_DISK   *Disk,
  OUT    INSTALL_RESULT *Result
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *Root;

  ZeroMem (Result, sizeof (*Result));
  Root = NULL;

  if (Disk->Verdict == InstallVerdictNotInstallable) {
    AsciiSPrint (Result->Detail, sizeof (Result->Detail), "refused: %a", Disk->Reason);
    return EFI_ACCESS_DENIED;
  }

  if (!Disk->GptValid || (Disk->EspFirstLba == 0) || !Disk->EspFat32) {
    AsciiSPrint (Result->Detail, sizeof (Result->Detail), "refused: %a", Disk->Reason);
    return EFI_ACCESS_DENIED;
  }

  if ((Disk->MbrKind == InstallMbrForeign) && !Disk->Stage1Present) {
    AsciiSPrint (Result->Detail, sizeof (Result->Detail),
                 "refused: the MBR code area holds another boot manager");
    return EFI_ACCESS_DENIED;
  }

  if (!Disk->EspRootWindow) {
    AsciiSPrint (Result->Detail, sizeof (Result->Detail), "refused: %a", Disk->Reason);
    return EFI_ACCESS_DENIED;
  }

  Status = OpenRoot (Disk, &Root);
  if (EFI_ERROR (Status) || (Root == NULL)) {
    AsciiSPrint (Result->Detail, sizeof (Result->Detail),
                 "cannot open the ESP as a file system (%r)", Status);
    return Status;
  }

  Status = BackupBeforeWrite (Disk, Root, Result);
  if (EFI_ERROR (Status)) {
    goto Done;
  }

  Status = WriteStage1 (Disk, Result);
  if (EFI_ERROR (Status)) {
    goto Done;
  }

  Status = WriteEspVbr (Disk, Result);
  if (EFI_ERROR (Status)) {
    goto Done;
  }

  Status = WriteEspFiles (Disk, Root, Result);
  if (EFI_ERROR (Status)) {
    goto Done;
  }

  if (!RootWindowHasBothEntries (Disk)) {
    AsciiSPrint (Result->Detail, sizeof (Result->Detail),
                 "READ-BACK: \\EFILDR20 and \\EFIVAR.BIN are not both in the first "
                 "cluster of the ESP root directory - the boot sector would not find them");
    Status = EFI_DEVICE_ERROR;
    goto Done;
  }

  //
  // The final proof: re-scan the disk with the same code the verify screen
  // uses and require the healthy verdict.
  //
  InstallRescan (Disk);
  if (Disk->Verdict != InstallVerdictHealthy) {
    AsciiSPrint (Result->Detail, sizeof (Result->Detail),
                 "read-back verdict is %a: %a",
                 InstallVerdictName (Disk->Verdict), Disk->Reason);
    Status = EFI_DEVICE_ERROR;
    goto Done;
  }

  Result->Verified = TRUE;

  //
  // Inform, never forbid: the advisory was shown by the screen, the user typed
  // the confirmation word, and the install ran.  Record the decision on the
  // target so the two-stage arrangement can be read back later.  A failure to
  // write the note does not undo the verified install.
  //
  if (InstallNeedsFirmwareAdvisory (Disk)) {
    if (!EFI_ERROR (WriteNonBootableRecord (Disk, Root))) {
      Result->NonBootableAcknowledged = TRUE;
    }
  }

  AsciiSPrint (
    Result->Detail,
    sizeof (Result->Detail),
    "backup %a, stage 1 %a, ESP boot sector %a, %d written, %d unchanged, %d backed up, "
    "read-back verified%a",
    Result->BackupWritten ? "written" : "kept",
    Result->Stage1Written ? "written" : "unchanged",
    Result->VbrWritten ? "written" : "unchanged",
    (UINT32)Result->FilesWritten,
    (UINT32)Result->FilesUnchanged,
    (UINT32)Result->FilesBackedUp,
    Result->NonBootableAcknowledged
    ? "; NVMe target: the firmware cannot start it, choice recorded in \\SSE42HV\\NONBOOTABLE.TXT"
    : ""
    );
  Status = EFI_SUCCESS;

Done:
  if (Root != NULL) {
    Root->Close (Root);
  }

  return Status;
}

EFI_STATUS
InstallVerifyOnly (
  IN OUT INSTALL_DISK   *Disk,
  OUT    INSTALL_RESULT *Result
  )
{
  UINT64  StartTsc;

  ZeroMem (Result, sizeof (*Result));
  StartTsc = AsmReadTsc ();
  InstallRescan (Disk);
  Result->VerifyTsc    = AsmReadTsc () - StartTsc;
  Result->VerifyMs     = InstallTscToMs (Result->VerifyTsc);
  Result->CompareBytes = Disk->CompareBytes;

  Result->Verified = (BOOLEAN)(Disk->Verdict == InstallVerdictHealthy);
  AsciiSPrint (Result->Detail, sizeof (Result->Detail),
               "verify-only: %a%a%a",
               InstallVerdictName (Disk->Verdict),
               (Disk->Reason[0] != '\0') ? " - " : "",
               Disk->Reason);
  return EFI_SUCCESS;
}

EFI_STATUS
InstallUninstall (
  IN OUT INSTALL_DISK   *Disk,
  OUT    INSTALL_RESULT *Result
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *Root;
  EFI_FILE_PROTOCOL  *File;
  UINT8              Backup[INSTALL_SECTOR];
  UINTN              Read;
  UINTN              Index;
  UINT64             BackedSize;

  ZeroMem (Result, sizeof (*Result));
  Root = NULL;

  if (!Disk->BackupPresent) {
    AsciiSPrint (Result->Detail, sizeof (Result->Detail),
                 "refused: no backup on the ESP (\\SSE42HV\\backup\\sector0-33.bin): "
                 "the MBR code area was not installed by this feature");
    return EFI_NOT_FOUND;
  }

  if (Disk->EspFirstLba == 0) {
    AsciiSPrint (Result->Detail, sizeof (Result->Detail), "refused: no ESP");
    return EFI_NOT_FOUND;
  }

  Status = OpenRoot (Disk, &Root);
  if (EFI_ERROR (Status) || (Root == NULL)) {
    AsciiSPrint (Result->Detail, sizeof (Result->Detail), "cannot open the ESP (%r)", Status);
    return Status;
  }

  //
  // Restore the sector-0 CODE BYTES only (0..445) from the first 512 bytes of
  // the backup.  The partition table is read and left alone: it may have
  // changed legitimately since the backup was taken, and restoring it would be
  // the one way this feature could destroy a partition table.
  //
  File   = NULL;
  Status = Root->Open (Root, &File, INSTALL_BACKUP_SECTORS_FILE, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status) || (File == NULL)) {
    AsciiSPrint (Result->Detail, sizeof (Result->Detail), "cannot open the sector backup");
    Root->Close (Root);
    return EFI_NOT_FOUND;
  }

  Read   = sizeof (Backup);
  Status = File->Read (File, &Read, Backup);
  File->Close (File);
  if (EFI_ERROR (Status) || (Read != INSTALL_SECTOR)) {
    AsciiSPrint (Result->Detail, sizeof (Result->Detail), "the sector backup is unreadable");
    Root->Close (Root);
    return EFI_VOLUME_CORRUPTED;
  }

  Status = ReadSectors (Disk, 0, INSTALL_SECTOR, mSector);
  if (EFI_ERROR (Status)) {
    Root->Close (Root);
    return Status;
  }

  if (CompareMem (mSector, mSse42HvStage1, INSTALL_CODE_AREA) == 0) {
    CopyMem (mSector, Backup, INSTALL_CODE_AREA);
    CopyMem (mSector2 + INSTALL_CODE_AREA,
             mSector + INSTALL_CODE_AREA,
             INSTALL_SECTOR - INSTALL_CODE_AREA);

    Status = WriteSectors (Disk, 0, INSTALL_SECTOR, mSector);
    if (EFI_ERROR (Status)) {
      AsciiSPrint (Result->Detail, sizeof (Result->Detail),
                   "restoring sector 0 failed (%r)", Status);
      Root->Close (Root);
      return Status;
    }

    Status = ReadSectors (Disk, 0, INSTALL_SECTOR, mSector);
    if (EFI_ERROR (Status) ||
        (CompareMem (mSector, Backup, INSTALL_CODE_AREA) != 0) ||
        (CompareMem (mSector + INSTALL_CODE_AREA,
                     mSector2 + INSTALL_CODE_AREA,
                     INSTALL_SECTOR - INSTALL_CODE_AREA) != 0))
    {
      AsciiSPrint (Result->Detail, sizeof (Result->Detail),
                   "READ-BACK MISMATCH after restoring sector 0");
      Root->Close (Root);
      return EFI_DEVICE_ERROR;
    }

    Result->RestoredMbr = TRUE;
  }

  //
  // The ESP's original boot sector, only while the current one is this
  // build's: restoring over somebody else's boot sector is not an uninstall.
  //
  if (Disk->EspVbrOurs) {
    File   = NULL;
    Status = Root->Open (Root, &File, INSTALL_BACKUP_VBR_FILE, EFI_FILE_MODE_READ, 0);
    if (!EFI_ERROR (Status) && (File != NULL)) {
      Read = sizeof (mSector2);
      if (!EFI_ERROR (File->Read (File, &Read, mSector2)) && (Read == INSTALL_SECTOR)) {
        if (!EFI_ERROR (WriteSectors (Disk, Disk->EspFirstLba, INSTALL_SECTOR, mSector2))) {
          Result->RestoredVbr = TRUE;
        }
      }

      File->Close (File);
    }
  }

  //
  // The files this feature replaced, from \SSE42HV\backup\files.
  //
  for (Index = 1; Index < ARRAY_SIZE (mFileSpecs); Index++) {
    if (!EspFileExists (Root, mFileSpecs[Index].BackupName, &BackedSize)) {
      continue;
    }

    (VOID)DeleteFile (Root, mFileSpecs[Index].Name);
    if (!EFI_ERROR (CopyFile (Root, mFileSpecs[Index].BackupName, Root, mFileSpecs[Index].Name))) {
      Result->FilesRestored++;
    }
  }

  Root->Close (Root);
  InstallRescan (Disk);
  AsciiSPrint (Result->Detail, sizeof (Result->Detail),
               "restored: MBR code bytes %a, ESP boot sector %a, %d file(s); verdict is now %a",
               Result->RestoredMbr ? "yes" : "no",
               Result->RestoredVbr ? "yes" : "no",
               (UINT32)Result->FilesRestored,
               InstallVerdictName (Disk->Verdict));
  return EFI_SUCCESS;
}

//
// ---------------------------------------------------------------------------
// Presentation helpers (pure ASCII, so the COM1 log and the screen agree).
// ---------------------------------------------------------------------------
//

CONST CHAR8 *
InstallVerdictName (
  IN INSTALL_VERDICT  Verdict
  )
{
  switch (Verdict) {
    case InstallVerdictHealthy:
      return "healthy";
    case InstallVerdictFilesDiffer:
      return "ESP files differ";
    case InstallVerdictHypervisorBypassed:
      return "HYPERVISOR BYPASSED";
    case InstallVerdictStage1Missing:
      return "stage 1 missing";
    case InstallVerdictFilesMissing:
      return "ESP files missing";
    case InstallVerdictBothMissing:
      return "both missing";
    default:
      return "not installable";
  }
}

CONST CHAR8 *
InstallVerdictShortName (
  IN INSTALL_VERDICT  Verdict
  )
{
  //
  // Only the one name is too long for the table's last column; everything else
  // is already short.  Keeping the long name in the log and the detail pane is
  // the point - the table gets the same state in fewer characters.
  //
  if (Verdict == InstallVerdictHypervisorBypassed) {
    return "BYPASSED";
  }

  return InstallVerdictName (Verdict);
}

VOID
InstallVerdictSummary (
  IN  INSTALL_DISK  *Disk,
  OUT CHAR8         *Buffer,
  IN  UINTN         Size
  )
{
  if (Disk->Verdict == InstallVerdictHypervisorBypassed) {
    AsciiSPrint (
      Buffer,
      Size,
      "HYPERVISOR BYPASSED: \\EFI\\BOOT\\BOOTX64.EFI was replaced (size/digest mismatch) - "
      "this disk will boot without the hypervisor; [I] repairs it"
      );
    return;
  }

  if (Disk->Verdict != InstallVerdictFilesDiffer) {
    AsciiSPrint (Buffer, Size, "%a", InstallVerdictName (Disk->Verdict));
    return;
  }

  if (!Disk->NvStoreOk) {
    AsciiSPrint (Buffer, Size, "ESP files differ: \\EFIVAR.BIN is not %d bytes", INSTALL_NV_STORE_BYTES);
  } else if (!Disk->MenuOk) {
    if (Disk->LoaderOk && Disk->DriverOk) {
      AsciiSPrint (
        Buffer,
        Size,
        "ESP files differ: \\EFI\\BOOT\\BOOTX64.EFI (boot loader replaced?)"
        );
    } else {
      AsciiSPrint (
        Buffer,
        Size,
        "ESP files differ: \\EFI\\BOOT\\BOOTX64.EFI (boot loader replaced?) and %a%a",
        Disk->LoaderOk ? "" : "\\EFILDR20 ",
        Disk->DriverOk ? "" : "\\Sse42HvDxe.efi"
        );
    }
  } else {
    AsciiSPrint (
      Buffer,
      Size,
      "ESP files differ: %a%a",
      Disk->LoaderOk ? "" : "\\EFILDR20 ",
      Disk->DriverOk ? "" : "\\Sse42HvDxe.efi"
      );
  }
}

VOID
InstallDescribe (
  IN  INSTALL_DISK *Disk,
  IN  UINTN        Index,
  OUT CHAR8        *Buffer,
  IN  UINTN        Size
  )
{
  if (Disk->Bytes >= ((UINT64)1 << 30)) {
    AsciiSPrint (
      Buffer,
      Size,
      "disk %d: %ld GiB%a style=%a esp=%d uefi=%a fw=%a (%a, %a) verdict=%a%a%a",
      (UINT32)Index,
      Disk->Bytes >> 30,
      Disk->ReadOnly ? " (ro)" : "",
      Disk->GptValid ? "GPT" : (Disk->LegacyMbr ? "MBR" : (Disk->HybridMbr ? "hybrid" : "?")),
      (UINT32)Disk->EspCount,
      Disk->UefiBootable ? "yes" : "no",
      InstallBootClassName (Disk->BootClass),
      Disk->Producer,
      Disk->BootEvidence,
      InstallVerdictName (Disk->Verdict),
      (Disk->Reason[0] != '\0') ? " - " : "",
      Disk->Reason
      );
  } else {
    AsciiSPrint (
      Buffer,
      Size,
      "disk %d: %ld MiB%a style=%a esp=%d uefi=%a fw=%a (%a, %a) verdict=%a%a%a",
      (UINT32)Index,
      Disk->Bytes >> 20,
      Disk->ReadOnly ? " (ro)" : "",
      Disk->GptValid ? "GPT" : (Disk->LegacyMbr ? "MBR" : (Disk->HybridMbr ? "hybrid" : "?")),
      (UINT32)Disk->EspCount,
      Disk->UefiBootable ? "yes" : "no",
      InstallBootClassName (Disk->BootClass),
      Disk->Producer,
      Disk->BootEvidence,
      InstallVerdictName (Disk->Verdict),
      (Disk->Reason[0] != '\0') ? " - " : "",
      Disk->Reason
      );
  }
}

CONST CHAR16 *
InstallFilePath (
  IN UINTN  Index
  )
{
  if (Index >= ARRAY_SIZE (mFileSpecs)) {
    return L"";
  }

  return mFileSpecs[Index].Name;
}

CONST CHAR8 *
InstallStage1Sha (
  VOID
  )
{
  return SSE42HV_GPT_STAGE1_SHA256;
}

UINT64
InstallSourceFileSize (
  IN INSTALL_DISK  *Disk,
  IN UINTN         Index
  )
{
  EFI_HANDLE                       Source;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *SimpleFs;
  EFI_FILE_PROTOCOL                *Root;
  UINT64                           Size;

  if (Index >= ARRAY_SIZE (mFileSpecs)) {
    return 0;
  }

  if (Index == 0) {
    return INSTALL_NV_STORE_BYTES;      // created, not copied: size is fixed
  }

  if (EFI_ERROR (FindSourceVolume (Disk, &Source)) || (Source == NULL)) {
    return 0;
  }

  SimpleFs = NULL;
  Root     = NULL;
  if (EFI_ERROR (gBS->HandleProtocol (Source, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&SimpleFs)) ||
      (SimpleFs == NULL) ||
      EFI_ERROR (SimpleFs->OpenVolume (SimpleFs, &Root)) || (Root == NULL))
  {
    return 0;
  }

  Size = 0;
  if (!EspFileExists (Root, mFileSpecs[Index].Name, &Size)) {
    Size = 0;
  }

  Root->Close (Root);
  return Size;
}
