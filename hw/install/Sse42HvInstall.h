/** @file
  Sse42Hv install / verify / repair for a GPT disk with an ESP.

  The user story this implements, in the order the screens present it:

    * scan every disk read-only and say, per disk, whether it is installable and
      why not;
    * install: back up the first 34 sectors and every file that would be
      replaced, write stage 1 into bytes 0..445 of the protective MBR, write
      DUET's FAT32 boot sector (with this ESP's own BPB) into the ESP's sector 0,
      and write/refresh the four boot files - then read everything back and
      verify it;
    * repair: the same operation is idempotent, so running it on an installed
      disk re-verifies and rewrites only what is missing or different;
    * uninstall: restore the backed-up sector-0 code bytes, the ESP's original
      boot sector and the files that were replaced.

  Safety rules (each one is enforced in code, see Sse42HvInstall.c):
    1. never resize a partition, never convert MBR->GPT, never format;
    2. the only bytes written outside the ESP are 0..445 of LBA 0 - the
       partition table (446..509) and 0x55AA are read, compared and left alone;
    3. refuse rather than guess on: no ESP, an ESP that is not FAT32, an ESP
       whose root window cannot hold the loader entries, a legacy MBR disk, a
       hybrid MBR, a dynamic/foreign partition table, a BitLocker volume, a
       read-only device, a block size that is not 512, an MBR code area that is
       neither zeroes nor our own bytes, and too little free space;
    4. every write is read back and compared before the screen says OK.

  The scan is what the `V` (verify-only) screen shows and what the installer
  re-runs afterwards; it never writes.

  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef SSE42HV_INSTALL_H_
#define SSE42HV_INSTALL_H_

#include <Uefi.h>
#include <Protocol/BlockIo.h>
#include <Protocol/SimpleFileSystem.h>

//
// How many disks the scan keeps.  A machine with more than eight block devices
// is not a target for this feature; the screen would not show them anyway.
//
#define INSTALL_MAX_DISKS       8

#define INSTALL_PATH_CHARS      72
#define INSTALL_NAME_CHARS      72
#define INSTALL_REASON_CHARS    96
#define INSTALL_DETAIL_CHARS    160

//
// Free space the install refuses to go below.  The four files are ~1.2 MiB and
// the backups another ~18 KiB, so 4 MiB leaves room for the FAT metadata the
// write itself allocates.
//
#define INSTALL_FREE_FLOOR      (4u * 1024u * 1024u)

//
// The code area of the protective MBR.  Bytes 446..509 are the partition table
// and 510..511 are 0x55AA; neither is ever written.
//
#define INSTALL_CODE_AREA       446
#define INSTALL_SECTOR          512
#define INSTALL_BACKUP_SECTORS  34
#define INSTALL_BACKUP_BYTES    (INSTALL_BACKUP_SECTORS * INSTALL_SECTOR)
#define INSTALL_NV_STORE_BYTES  0x4000

#define INSTALL_DIR            L"\\SSE42HV"
#define INSTALL_BACKUP_DIR     L"\\SSE42HV\\backup"
#define INSTALL_BACKUP_FILES   L"\\SSE42HV\\backup\\files"
#define INSTALL_BACKUP_SECTORS_FILE  L"\\SSE42HV\\backup\\sector0-33.bin"
#define INSTALL_BACKUP_VBR_FILE      L"\\SSE42HV\\backup\\esp-vbr.bin"
#define INSTALL_BACKUP_MANIFEST      L"\\SSE42HV\\backup\\manifest.txt"

#define INSTALL_LOADER_NAME    L"\\EFILDR20"
#define INSTALL_NVSTORE_NAME   L"\\EFIVAR.BIN"
#define INSTALL_DRIVER_NAME    L"\\Sse42HvDxe.efi"
#define INSTALL_MENU_NAME      L"\\EFI\\BOOT\\BOOTX64.EFI"

/**
  What the MBR code area (bytes 0..445) currently holds.
**/
typedef enum {
  InstallMbrZero = 0,           ///< all zeroes: a stock protective MBR
  InstallMbrOurs,               ///< byte-for-byte the stage 1 this build carries
  InstallMbrForeign             ///< anything else: another boot manager
} INSTALL_MBR_KIND;

/**
  The verdict the screen shows.  The first four are installable states (install
  or repair makes them healthy); the last one is a refusal with a reason.
**/
typedef enum {
  InstallVerdictNotInstallable = 0,
  InstallVerdictHealthy,        ///< stage 1 + all four ESP files present
  InstallVerdictStage1Missing,  ///< ESP files present, MBR code area is zeroes
  InstallVerdictFilesMissing,   ///< stage 1 present, one or more ESP files absent
  InstallVerdictBothMissing     ///< neither: a fresh ESP from this feature's view
} INSTALL_VERDICT;

/**
  Everything the scan knows about one disk.  Read-only: filling this structure
  issues no write to the device.
**/
typedef struct {
  EFI_HANDLE                  Handle;        ///< whole-disk block I/O handle
  EFI_BLOCK_IO_PROTOCOL       *BlockIo;
  UINT64                      Bytes;
  UINT32                      BlockSize;
  BOOLEAN                     ReadOnly;
  CHAR16                      Name[INSTALL_NAME_CHARS];
  CHAR16                      PathText[INSTALL_PATH_CHARS];

  //
  // Partition-table style.
  //
  BOOLEAN                     ProtectiveMbr;  ///< one 0xEE entry, nothing else
  BOOLEAN                     HybridMbr;      ///< 0xEE plus real entries
  BOOLEAN                     LegacyMbr;      ///< no 0xEE: a plain MBR disk
  BOOLEAN                     GptValid;       ///< header + entry CRC both verify
  BOOLEAN                     DynamicDisk;    ///< LDM metadata seen
  BOOLEAN                     BitLocker;      ///< -FVE-FS- on a data partition
  UINT32                      BitLockerPartition;
  UINT32                      PartitionCount;

  //
  // The ESP, when there is one.
  //
  EFI_HANDLE                  EspVolumeHandle;  ///< its SimpleFileSystem handle
  UINT32                      EspCount;
  UINTN                       EspIndex;
  UINT64                      EspFirstLba;
  UINT64                      EspLastLba;
  UINT32                      EspPartitionNumber;
  BOOLEAN                     EspFat32;
  UINT32                      EspClusterBytes;
  UINT32                      EspSectorsPerCluster;
  UINT32                      EspRootSlots;
  UINT32                      EspRootUsed;
  UINT64                      EspFreeBytes;
  BOOLEAN                     EspFreeKnown;
  BOOLEAN                     EspBpbValid;
  BOOLEAN                     EspVbrOurs;
  BOOLEAN                     EspRootWindow;  ///< loader+NV store visible to bs32

  //
  // What is already there.
  //
  INSTALL_MBR_KIND            MbrKind;
  BOOLEAN                     Stage1Present;
  BOOLEAN                     HaveLoader;
  BOOLEAN                     HaveNvStore;
  BOOLEAN                     HaveDriver;
  BOOLEAN                     HaveMenu;
  BOOLEAN                     FilesPresent;
  BOOLEAN                     BackupPresent;
  BOOLEAN                     BackupComplete;

  INSTALL_VERDICT             Verdict;
  CHAR8                       Reason[INSTALL_REASON_CHARS];
} INSTALL_DISK;

/**
  What one install / uninstall did, for the result screen and the COM1 log.
**/
typedef struct {
  BOOLEAN     BackupWritten;
  BOOLEAN     Stage1Written;
  BOOLEAN     VbrWritten;
  UINTN       FilesWritten;
  UINTN       FilesUnchanged;
  UINTN       FilesBackedUp;
  BOOLEAN     Verified;
  BOOLEAN     RestoredMbr;
  BOOLEAN     RestoredVbr;
  UINTN       FilesRestored;
  CHAR8       Detail[INSTALL_DETAIL_CHARS];
} INSTALL_RESULT;

/**
  Tell the installer which volume this boot manager was loaded from, so it can
  copy \EFILDR20, \Sse42HvDxe.efi and \EFI\BOOT\BOOTX64.EFI from the medium the
  user booted.  Call once, before the first InstallScan().
**/
VOID
InstallSetSelfVolume (
  IN EFI_HANDLE  VolumeHandle
  );

/**
  Scan every whole-disk block device.  Read-only.

  @param[out] Disks     Array of at least MaxDisks entries.
  @param[in]  MaxDisks  Capacity of Disks.
  @param[out] Count     Number of entries filled in.

  @retval EFI_SUCCESS  The scan ran (individual disks may still be refused).
**/
EFI_STATUS
InstallScan (
  OUT INSTALL_DISK  *Disks,
  IN  UINTN         MaxDisks,
  OUT UINTN         *Count
  );

/**
  Re-scan the single disk Disk describes and refresh its verdict.  Read-only.

  @param[in,out] Disk  The disk; its Handle identifies it.
**/
EFI_STATUS
InstallRescan (
  IN OUT INSTALL_DISK  *Disk
  );

/**
  Install or repair.  Writes only after every precondition passed, then reads
  everything back.

  @param[in,out] Disk    The disk, from InstallScan().
  @param[out]    Result  What was written and whether the read-back matched.
**/
EFI_STATUS
InstallApply (
  IN OUT INSTALL_DISK   *Disk,
  OUT    INSTALL_RESULT *Result
  );

/**
  Verify only: re-scan the disk and report, writing nothing.

  @param[in,out] Disk    The disk; its Verdict is refreshed.
  @param[out]    Result  Result->Verified is TRUE when the disk is healthy.
**/
EFI_STATUS
InstallVerifyOnly (
  IN OUT INSTALL_DISK   *Disk,
  OUT    INSTALL_RESULT *Result
  );

/**
  Uninstall: restore the backed-up sector-0 code bytes, the ESP's original boot
  sector and the files the install replaced.  Refuses when no backup exists or
  when the disk currently holds something that is not this feature's bytes.

  @param[in,out] Disk    The disk.
  @param[out]    Result  What was restored.
**/
EFI_STATUS
InstallUninstall (
  IN OUT INSTALL_DISK   *Disk,
  OUT    INSTALL_RESULT *Result
  );

/**
  The verdict as a short ASCII name, for the table and the log.
**/
CONST CHAR8 *
InstallVerdictName (
  IN INSTALL_VERDICT  Verdict
  );

/**
  One-line ASCII summary of a disk (model/size/style/ESP/verdict), for COM1.
**/
VOID
InstallDescribe (
  IN  INSTALL_DISK *Disk,
  IN  UINTN        Index,
  OUT CHAR8        *Buffer,
  IN  UINTN        Size
  );

/**
  The size in bytes of one of the four boot files as the install would write
  it, or 0 when it cannot be measured.  Index order matches the confirmation
  screen: 0 \EFIVAR.BIN, 1 \EFILDR20, 2 \Sse42HvDxe.efi, 3 \EFI\BOOT\BOOTX64.EFI.
**/
UINT64
InstallSourceFileSize (
  IN INSTALL_DISK  *Disk,
  IN UINTN         Index
  );

/**
  The path of one of the four boot files on the ESP (Index 0..3).
**/
CONST CHAR16 *
InstallFilePath (
  IN UINTN  Index
  );

/**
  The stage-1 SHA256 as a 64-character ASCII string (the confirmation screen
  shows its first 16 characters).  One source: the generated header.
**/
CONST CHAR8 *
InstallStage1Sha (
  VOID
  );

#endif // SSE42HV_INSTALL_H_
