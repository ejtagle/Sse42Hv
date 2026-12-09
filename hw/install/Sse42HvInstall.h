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
    * verify: re-scan read-only and compare the four ESP files with the source
      volume (the running stick), by size + digest for the three executable
      files and by size for the live NV store.  A file that is present but not
      this build's is its own verdict - `ESP files differ`, naming the file -
      never `healthy`.  When the file that differs is the generic loader
      `\EFI\BOOT\BOOTX64.EFI` while the other three ESP files are this build's,
      the verdict is the distinct, louder `HYPERVISOR BYPASSED`: that disk
      boots - but straight to whatever replaced the menu, without this
      hypervisor.  The scan also reports whether the disk is UEFI-bootable
      (the generic ESP loader exists), a field independent of the legacy
      verdict because UEFI firmware never executes LBA 0;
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
#define INSTALL_REASON_CHARS    160
#define INSTALL_DETAIL_CHARS    160
#define INSTALL_EVIDENCE_CHARS  72
#define INSTALL_PRODUCER_CHARS  40

//
// Where the BIOS/firmware can start a boot loader from this disk.
//
// The install writes stage 1 into bytes 0..445 of LBA 0, and the firmware is
// what executes it (INT 19h -> INT 13h).  A disk the firmware cannot see can
// hold that MBR perfectly and still never run it, so the screen must say so
// BEFORE the write, not after the machine fails to start.
//
// The classification uses the two facts the firmware exposes, never a vendor
// or model list:
//
//   * the DEVICE PATH: a Messaging/NVMe namespace node means the block device
//     was produced by an NVMe driver (ours, in this menu's UEFI world), not by
//     the firmware's own INT 13h.  This machine class has no firmware NVMe
//     driver and no option ROM for it, so LBA 0 there is dead code;
//   * the PRODUCING DRIVER: Int13BlockIoDxe publishes a vendor node carrying
//     the BIOS drive number - the disk is the firmware's own view of itself,
//     and is bootable by construction.  ATA/AHCI pass-through is the other
//     firmware-bootable shape (the board's BIOS owns the controller).
//
// Anything else is deliberately NOT called bootable.  "Unknown" is a real
// answer: the advisory then says the firmware boot is not guaranteed instead
// of guessing, because a wrong "bootable" is the failure this feature exists
// to prevent.
//
typedef enum {
  InstallBootUnknown = 0,   ///< no positive evidence: NOT guaranteed bootable
  InstallBootFirmware,      ///< the firmware owns the device: bootable
  InstallBootFirmwareCant   ///< NVMe: the firmware has no driver for it
} INSTALL_BOOT_CLASS;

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
//
// The durable record of "the user was told this disk cannot be started by the
// firmware, and chose to continue".  It lives on the target ESP next to the
// installed files, so a later verify (or a person) can read what was decided
// without the original screen.  Never a refusal: the install proceeds.
//
#define INSTALL_NONBOOTABLE_RECORD   L"\\SSE42HV\\NONBOOTABLE.TXT"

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
  The verdict the screen shows.  Every state except NotInstallable is
  installable (install or repair makes it healthy); NotInstallable is a refusal
  with a reason.

  Healthy and FilesDiffer are deliberately distinct: "the four files are there
  but one of them is not this build's" is a different break from "a file is
  missing", because the repair is the same but the cause - a boot loader a
  Windows feature update replaced, for instance - is worth naming.

  HypervisorBypassed is the sharpest of the content mismatches and is kept
  separate from FilesDiffer on purpose: stage 1, `\EFILDR20`, `\EFIVAR.BIN` and
  `\Sse42HvDxe.efi` are this build's, but `\EFI\BOOT\BOOTX64.EFI` - the file the
  legacy chain loads last - is not.  The disk therefore still boots, but it
  boots *something else* instead of this menu, so the hypervisor never runs.
  That is a different sentence from "one of the files differs", and the user
  asked for exactly that sentence: HYPERVISOR BYPASSED.
**/
typedef enum {
  InstallVerdictNotInstallable = 0,
  InstallVerdictHealthy,            ///< stage 1 + four files present, contents match
  InstallVerdictFilesDiffer,        ///< another ESP file's contents are not this build's
  InstallVerdictHypervisorBypassed, ///< only the menu (\EFI\BOOT\BOOTX64.EFI) differs
  InstallVerdictStage1Missing,      ///< ESP files present, MBR code area is zeroes
  InstallVerdictFilesMissing,       ///< stage 1 present, one or more ESP files absent
  InstallVerdictBothMissing         ///< neither: a fresh ESP from this feature's view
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
  // Can the firmware itself start a boot loader from this disk?  See the enum
  // comment above: the answer comes from the device path and the producing
  // driver, never from a model list.  BootEvidence is the one-line reason the
  // screen and COM1 show, so "unknown" is explained instead of hidden.
  //
  INSTALL_BOOT_CLASS          BootClass;
  CHAR8                       BootEvidence[INSTALL_EVIDENCE_CHARS];
  CHAR8                       Producer[INSTALL_PRODUCER_CHARS];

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

  //
  // Independent of the legacy-boot verdict: on a UEFI machine the firmware
  // never executes LBA 0, it reads the GPT and loads \EFI\BOOT\BOOTX64.EFI.
  // TRUE when that file is present on this disk's ESP (the generic ESP loader
  // path), FALSE otherwise - including on a disk refused for the legacy path.
  //
  BOOLEAN                     UefiBootable;

  //
  // What the ESP's files actually hold.  The three executable files are
  // compared by size AND digest against the volume this boot manager was
  // loaded from; \EFIVAR.BIN is compared by size only (16 KiB), because it is
  // DUET's live variable store: its contents legitimately change on every
  // boot where DUET flushes variables through the FAT driver, so digesting it
  // would report every booted disk as broken and install would refuse to
  // "repair" it (it creates the store once and never rewrites it).
  //
  BOOLEAN                     LoaderOk;             ///< \EFILDR20 contents match
  BOOLEAN                     NvStoreOk;            ///< \EFIVAR.BIN is exactly 16 KiB
  BOOLEAN                     DriverOk;             ///< \Sse42HvDxe.efi contents match
  BOOLEAN                     MenuOk;               ///< \EFI\BOOT\BOOTX64.EFI matches
  BOOLEAN                     FilesDiffer;          ///< present, but not this build's
  BOOLEAN                     ContentsCompared;     ///< the three code files were digested
  BOOLEAN                     SameSourceVolume;     ///< the source IS this ESP: no independent check
  UINT64                      NvStoreBytes;
  UINT64                      CompareBytes;         ///< bytes the comparison streamed

  INSTALL_VERDICT             Verdict;
  CHAR8                       Reason[INSTALL_REASON_CHARS];
} INSTALL_DISK;

/**
  What one install / uninstall / verify did, for the result screen and the
  COM1 log.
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
  //
  // TRUE when the target was an NVMe disk (the firmware cannot start from it)
  // and the install continued because the user typed the confirmation word:
  // the advisory was shown and the choice was recorded in
  // \SSE42HV\NONBOOTABLE.TXT.  FALSE on every firmware-bootable target, so the
  // default behaviour for those disks is bit-for-bit unchanged.
  //
  BOOLEAN     NonBootableAcknowledged;
  //
  // Verify-only cost, so the COM1 log records what the content comparison
  // streamed and how long the rescan took.  VerifyMs is 0 only when even the
  // 10 ms Stall calibration fails; VerifyTsc is always valid.
  //
  UINT64      CompareBytes;
  UINT64      VerifyTsc;
  UINT32      VerifyMs;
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

  The re-scan compares the three executable ESP files' size AND digest (and
  the NV store's size) against the volume this boot manager was loaded from,
  so a replaced boot loader is a distinct verdict - `ESP files differ`, or
  `HYPERVISOR BYPASSED` when the replaced file is the loader itself and the
  other three are this build's - never `healthy`.  When that source volume is
  the disk's own ESP the comparison is degenerate and the reason line says so;
  boot the stick for an independent check.

  @param[in,out] Disk    The disk; its Verdict is refreshed.
  @param[out]    Result  Result->Verified is TRUE only for a healthy disk;
                         CompareBytes/VerifyTsc/VerifyMs record the cost.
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
  The verdict as a name that fits the fixed-width disk table (17 characters at
  MENU_COLS).  `HYPERVISOR BYPASSED` does not fit there, so the table uses
  `BYPASSED` while the log, the detail pane and the result screen keep the full
  name - the table is a summary, not the statement.
**/
CONST CHAR8 *
InstallVerdictShortName (
  IN INSTALL_VERDICT  Verdict
  );

/**
  The boot class as the word the install table, the detail pane and COM1 use:
  `boot` for firmware-bootable, `NO` for NVMe (the firmware cannot), `?` for
  unknown (not guaranteed).  Short on purpose: the table is 79 columns.
**/
CONST CHAR8 *
InstallBootClassName (
  IN INSTALL_BOOT_CLASS  Class
  );

/**
  Classify a block device by its device path alone.  This is the discriminator
  the installer and the boot menu share; it writes nothing and allocates
  nothing.

  Order matters, and it is the conservative one:
    1. a Messaging/NVMe namespace node  -> InstallBootFirmwareCant.  The device
       path says an NVMe driver produced this block device, and the firmware of
       this machine class has no NVMe driver, so it never enumerates the disk
       and never executes its LBA 0;
    2. the Int13BlockIoDxe vendor node (the GUID patch 0008 publishes, carrying
       the BIOS drive number) -> InstallBootFirmware.  This device object IS the
       firmware's own INT 13h view, so the firmware can start from it by
       construction;
    3. a Messaging/ATAPI (ATA/AHCI) node -> InstallBootFirmware.  The firmware
       owns the controller in this machine class; the pass-through driver is
       reporting what INT 13h already offered;
    4. anything else (native USB mass storage, virtual/unknown producers) ->
       InstallBootUnknown.  It is NOT called bootable: a USB disk is bootable
       only when the firmware's own INT 13h owns it, which the device path
       cannot prove here.

  @param[in]  Path      Device path to classify (may be NULL).
  @param[out] Evidence  Optional: one ASCII line naming the node that decided
                        it, or why nothing did.
  @param[in]  Size      Capacity of Evidence.
**/
INSTALL_BOOT_CLASS
InstallBootClassifyDevicePath (
  IN  CONST EFI_DEVICE_PATH_PROTOCOL  *Path,
  OUT CHAR8                           *Evidence  OPTIONAL,
  IN  UINTN                           Size
  );

/**
  The producing driver's name for one disk, best effort: the driver binding
  handle recorded on the BlockIo protocol opening, asked for its component
  name.  Empty when the firmware keeps no such name (a virtual disk, a test
  handle); the caller treats that as unknown, never as a verdict.
**/
VOID
InstallProducerName (
  IN  INSTALL_DISK  *Disk,
  OUT CHAR8         *Buffer,
  IN  UINTN         Size
  );

/**
  Is this the exact advisory case?  TRUE only for InstallBootFirmwareCant,
  i.e. the device path says NVMe.  Unknown disks get their own, weaker
  sentence and deliberately no recommendation to install elsewhere: this
  function is not "not bootable", it is "the firmware has no driver for it".
**/
BOOLEAN
InstallNeedsFirmwareAdvisory (
  IN CONST INSTALL_DISK  *Disk
  );

/**
  The advisory text, unchanged from the words the requirement fixed.  It is one
  paragraph; the caller wraps it.  Never a refusal: the caller offers the
  continue-anyway path and the installer records the choice.
**/
CONST CHAR8 *
InstallAdvisoryText (
  VOID
  );


/**
  Is Volume's boot chain bypassed relative to the bytes the menu is running
  from?

  The exact user-visible case: Volume carries this project's `\EFILDR20`,
  `\EFIVAR.BIN` and `\Sse42HvDxe.efi`, and `\EFI\BOOT\BOOTX64.EFI` exists, but
  that loader's SIZE or CONTENT differs from ReferencePath on ReferenceVolume -
  the file the running boot manager was loaded from, i.e. this build's menu.
  Such a volume still boots through stage 1 and DUET, but the last step loads
  something that is not this menu, so no hypervisor.

  Read-only.  Detail (when non-NULL) receives one ASCII line naming the file and
  which of size/digest mismatched, for the COM1 log.

  @retval TRUE   the chain is bypassed; FALSE otherwise (including when any of
                 the four files is absent: a missing file is its own verdict).
**/
BOOLEAN
InstallVolumeChainBypassed (
  IN  EFI_HANDLE  Volume,
  IN  EFI_HANDLE  ReferenceVolume,
  IN  CONST CHAR16 *ReferencePath,
  OUT CHAR8       *Detail  OPTIONAL,
  IN  UINTN       DetailSize
  );

/**
  The verdict as the one line the detail pane and the result screen show.  For
  ESP files differ it names the file that is not this build's, so the operator
  reads "\\EFI\\BOOT\\BOOTX64.EFI (boot loader replaced?)" instead of a generic
  "contents differ".  For HYPERVISOR BYPASSED it is the full sentence: the file
  that was replaced, how it was detected, the consequence, and the key that
  repairs it.
**/
VOID
InstallVerdictSummary (
  IN  INSTALL_DISK  *Disk,
  OUT CHAR8         *Buffer,
  IN  UINTN         Size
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
