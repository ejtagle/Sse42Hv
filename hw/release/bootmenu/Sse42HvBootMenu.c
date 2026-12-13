/** @file
  Sse42Hv Boot Manager - the \EFI\BOOT\BOOTX64.EFI application of the generic
  legacy-BIOS USB boot image.

  It replaces the old Sse42HvLauncher, which hard-coded the Windows Boot
  Manager.  The chain is the same up to the hypervisor:

    1. DUET's BDS loads this application from the FAT32 boot volume.
    2. This application loads and starts \Sse42HvDxe.efi and CHECKS the
       returned status.  The hypervisor's entry point runs the emulator KAT,
       the CPU gate, VMXON, the MADT work and the S3 policy pass, and returns
       an error if any of that fails.  When that happens the menu STAYS UP and
       the read-only diagnostics explain it: the status block names the cause
       (the driver's own refusal record when it published one, the CPUID VT-x
       bit, IA32_FEATURE_CONTROL read with rdmsr, and the driver's own returned
       status) and `D` opens the detail screen.  The countdown will NEVER boot a
       guest under a hypervisor that is not there, and Enter refuses too; the
       only way past the gate is the deliberate `O` then `Y` override, which
       says on screen and in the log that the guest runs natively, without
       SSE4.2/POPCNT/XSAVE emulation.  (v60, first real-hardware boot: the old
       code halted with `DRIVER FAILED`, which is the opposite of diagnosable.)
    3. It enumerates bootable EFI media on every
       EFI_SIMPLE_FILE_SYSTEM_PROTOCOL volume, paints the menu, and lets the
       user choose (or boot the first entry after a timeout).  An empty list
       is an INSTRUCTION, not a terminal state: `no bootable media - plug one
       in and press R`, and the key loop keeps running so a medium can
       actually be plugged in.  Every enumeration also reports what it saw
       (EFI_BLOCK_IO versus SimpleFileSystem handles) and, when no file system
       is bound, scans the block device directly for an MBR/GPT partition
       carrying a FAT32 volume with \EFI\BOOT\BOOTX64.EFI.  Nothing on that
       path writes: no disk write, no CMOS, no flash.
    4. The selection is LoadImage()d and StartImage()d.  This application
       never calls ExitBootServices: the booted loader does, which is what
       fires the hypervisor's deferred VMLAUNCH.  The ordering of the old
       launcher is therefore unchanged for a menu-driven chain.

  Nothing here is a driver: it does not touch VMX, does not write any MSR,
  does not write ACPI tables or the memory map, and does not change driver
  behaviour.  The one MSR it touches is read-only: IA32_FEATURE_CONTROL.

  Console: DUET runs in VGA text mode.  Every screen row is written to ConOut
  when it is usable, painted directly into the 0xB8000 text framebuffer when
  it is not (the same fallback the driver's panic path uses), and mirrored on
  COM1 as plain ASCII so an emulator run is reviewable without a screen.  The
  COM1 lines that start with "SSE42HV-BOOTMENU:" are the machine-readable
  evidence the release probe asserts on.  In a SHIPPED build COM1 is not
  programmed (see SerialInit below): the firmware may own that UART, so the
  COM1 mirror is best-effort and the screen is the board's record.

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
#include <Library/UefiRuntimeServicesTableLib.h>

#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/DiskIo.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/PciIo.h>
#include <Protocol/PciRootBridgeIo.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/SimpleTextOut.h>

#include <Guid/Acpi.h>
#include <Guid/FileInfo.h>
#include <IndustryStandard/Acpi.h>

#include "Sse42HvBootGfx.h"
#include "Sse42HvBootText.h"
#include "Sse42HvCpuidEvidence.h"
#include "Sse42HvInstall.h"
#include "Sse42HvInt13Probe.h"
#include "Sse42HvRefusal.h"
#include "Sse42HvUsbProbe.h"
#include "Sse42HvVersion.h"

//
// The enable-virtualization flow: the pure decision/plan/text module and
// the read-only flash reader it feeds.  Both are also compiled by the host
// test (tools/bios/test_vtx_enable.py); this file is only the UEFI adapter.
//
#include "Sse42HvVtxEnable.h"
#include "vtx_rom_read.h"

//
// The hypervisor's presence-only protocol.  Declared by Sse42HvDxe.dec, which
// this module's INF names in [Packages], so the tree keeps exactly one
// definition of the value.
//
extern EFI_GUID  gSse42HvProtocolGuid;

//
// The hypervisor's refusal record (Sse42HvRefusal.h), also declared by the
// package DEC.  Installed by the driver only when it refused, on a handle of
// its own and pointing at runtime-pool memory, precisely so it survives the
// image unload StartImage() performs after a failed entry point.
//
extern EFI_GUID  gSse42HvRefusalProtocolGuid;

//
// Screen geometry.  Rows are 79 characters wide, not 80: a text console that
// wraps a full-width write on the last row scrolls, which would erase the
// banner exactly when the interesting line is printed.
//
#define MENU_COLS            79
//
// The 80x25 page carries the build identity on row 0 ("  Version <base> build
// <commit>"), from the same Sse42HvVersion.h macro the graphics page and the
// [S] page use.  A row that does not fit is a build defect, not something to
// discover on a photograph: assert it here, where MENU_COLS is defined, so the
// width is measured rather than assumed (the recent [D] row overflow is the
// lesson).
//
STATIC_ASSERT (
  sizeof ("  " SSE42HV_BOOT_VERSION_LINE) <= MENU_COLS + 1,
  "the 80x25 menu version row must fit MENU_COLS"
  );
//
// The 0xB8000 text framebuffer is 80 columns wide.  MENU_COLS is the printable
// width (one column is left alone so a firmware cursor/attribute at 79 is not
// trampled), but the ROW STRIDE is the hardware's 80.  Using MENU_COLS as the
// stride shifted every row one cell left of the previous one, so the text
// fallback painted a diagonal skew instead of a screen - measured in the
// BX_VGA_DUMP capture of the 80x25 fallback, where each row's text started one
// column earlier than the row above it.
//
#define MENU_TEXT_STRIDE     80
#define MENU_ROWS            25
#define MENU_TABLE_ROWS      13
#define MENU_TEXT_ATTR       0x07
//
// VGA attributes used by the styled rows.  The 16-colour text palette cannot
// carry #A0A0A0 / #FFE87C / #FFA64D exactly, so the nearest readable values are
// used and reported: 0x07 light grey for the graphics hint grey, 0x0E yellow
// for the light yellow copyright, 0x06 brown for the light orange appeal (the
// closest the palette has to orange; there is no orange attribute).
//
#define MENU_KEY_ATTR        0x1F   // white on blue: the bracketed key runs
#define MENU_COPYRIGHT_ATTR  0x0E   // yellow
#define MENU_SUPPORT_ATTR    0x06   // brown (orange substitute)
//
// The bypass verdict's fallback attribute: white on red.  It is the one state
// that must not read like "healthy" (light grey table rows) or "missing"
// (INSTALL_STYLE_WARN's light red text), so it owns a band, not a colour.
//
#define MENU_ALERT_ATTR      0x4F   // white on red
#define MENU_WARN_ATTR       0x0C   // light red, for one table row
#define MENU_TEXT_BASE       0x000B8000ULL

#ifndef MENU_COM1_BASE
//
// Test builds that boot under a firmware whose console is mirrored to COM1
// (OVMF with a serial console) move the machine-readable log to COM2, so the
// two writers cannot interleave mid-line.  The shipped build always uses COM1.
//
#define MENU_COM1_BASE       0x3F8
#endif
#define MENU_COM1_LINE_MAX   600

#define MENU_MAX_ENTRIES     32
#define MENU_MAX_VOLUMES     8
#define MENU_TIMEOUT_SECS    10
#define MENU_SPLASH_MS       2500
#define MENU_DSDT_SCAN_MAX   (1024U * 1024U)

//
// Persistent configuration, on the volume this boot manager was loaded from
// (not the target OS volume, and deliberately not UEFI variables: the NVRAM
// store on a shared ESP has the contiguous-chain caveat documented in
// docs/INSTALL_FLOW.md section 6, and a file has no such dependency).
//
//   \SSE42HV\BOOTMENU.CFG   the settings (plain text, human editable)
//   \SSE42HV\BOOTMENU.TMP   the file being written
//   \SSE42HV\BOOTMENU.OLD   the previous generation, kept while the new one
//                           replaces the current name, and read as a fallback
//
// FAT has no atomic replace, so a save is: write + flush + read-back TMP, move
// the current generation to OLD, move TMP to the current name, delete OLD.  At
// every instant at least one complete generation exists under one of the two
// names, and the reader tries the current name, then OLD, then defaults.  The
// rationale is repeated in docs/INSTALL_FLOW.md.
//
#define MENU_CONFIG_DIR       L"\\SSE42HV"
#define MENU_CONFIG_PATH      L"\\SSE42HV\\BOOTMENU.CFG"
#define MENU_CONFIG_TMP       L"\\SSE42HV\\BOOTMENU.TMP"
#define MENU_CONFIG_OLD       L"\\SSE42HV\\BOOTMENU.OLD"
#define MENU_CONFIG_MAX       (16u * 1024u)
#define MENU_CONFIG_VALUE_MAX 64
#define MENU_TIMEOUT_MAX      3600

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
// Row map (0-based; see PaintMenu).  Two footer rows are needed now: the
// copyright on its own centred line and the support appeal on the next one.
// The message row moved to the free blank line above the table so the footers
// keep rows 23 and 24.
//
// v60 (first real-hardware boot): the 80x25 page carries TWO key rows.  The
// single-row key line was already 82 columns for its 79-column row, so the
// capture showed it cut mid-word (`[R/Esc] Res`), and the diagnostics key
// would have made that worse.  One table row (13 -> 12) buys the second key
// row; the graphics page keeps all 13 table rows and one measured key line,
// because its width is computed from the same renderer that draws it.
//
#define MENU_TEXT_TABLE_ROWS 12
#define ROW_TITLE            1
#define ROW_HYPERVISOR       3
#define ROW_CPUS             4
#define ROW_S3               5
#define ROW_MESSAGE          6
#define ROW_TABLE_HEADER     7
#define ROW_TABLE_FIRST      8
#define ROW_KEYS             (ROW_TABLE_FIRST + MENU_TEXT_TABLE_ROWS)  // 20
#define ROW_KEYS_2           (ROW_KEYS + 1)                             // 21
#define ROW_STATUS           (ROW_KEYS + 2)                             // 22
#define ROW_COPYRIGHT        (ROW_KEYS + 3)                             // 23
#define ROW_SUPPORT          (ROW_KEYS + 4)                             // 24

//
// The enable-virtualization flow's state and entry points.  The functions live
// at the end of this file (they need the file/config helpers above); the state
// is declared here because the menu, the status row and [D] all read it.
//
STATIC VTX_ENABLE_CPU       mVtxCpu;
STATIC VTX_ENABLE_RESULT    mVtxResult;
STATIC VTX_ROM_ANALYSIS     mVtxAnalysis;
STATIC VTX_ROM_READ_RESULT  mVtxRead;
STATIC UINT8                mVtxCmos[VTX_ENABLE_CMOS_BYTES];
STATIC VTX_WORKSPACE        mVtxWork;
STATIC UINT8               *mVtxRom;
STATIC UINT8               *mVtxDecode;
STATIC BOOLEAN              mVtxPrepared;
STATIC BOOLEAN              mVtxSuppressOffer;   // a previous attempt is on the medium
STATIC CHAR8                mVtxHeadline[96];
STATIC CHAR8                mVtxExplain[1400];
STATIC CHAR8                mVtxReport[MENU_COLS + 1];
STATIC CHAR8                mVtxDumpName[32];
STATIC CHAR16               mVtxDumpPath[64];

#define VTX_ATTEMPT_PATH  L"\\SSE42HV\\VTX_ATTEMPT.TXT"
#define VTX_ROM_MAX       (8u * 1024u * 1024u)
#define VTX_DECODE_MAX    (512u * 1024u)

STATIC VOID     VtxPrepare (VOID);
STATIC BOOLEAN  VtxOfferAvailable (VOID);
STATIC VOID     ShowVtxEnable (VOID);

#if defined(SSE42HV_BOOTMENU_VTX_AUTOTEST)
STATIC VOID     VtxAutotestLogCmos (IN CONST CHAR8 *When, IN CONST UINT8 *Cmos);
//
// Test-only fault injection for the restore-on-failure arm: the next write to
// this logical byte claims success but does not happen, so the plan's read-back
// sees the old value and VtxConfirmAndWrite() must restore what it changed.
//
STATIC UINT8    mVtxCmosDropWriteIndex = 0xFF;
#endif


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

//
// One bootable volume, with the MEDIA IDENTITY the boot list deduplicates on.
//
// The identity is deliberately NOT the label, the size or the content.  The
// board this menu was written for exposes ONE USB stick under two BIOS drive
// numbers: a single-stick boot showed the same FAT32 "SSE42HV" 256 MiB volume
// as vol0.1 and vol2.1 of the [D] page, and the menu listed it twice.  A menu
// that treats every SimpleFileSystem handle as a medium lists it twice.
//
// The identity rule, stated once: ONE ENTRY PER (MEDIUM, LOADER PATH).
//
//   INT13-published volume (the BIOS is the only producer on the board):
//       ( EDD 3.0 device-path hash, partition number )
//     The BIOS answers the *hardware* device path in AH=48h.  Two drive
//     numbers that alias one stick answer the same path, so they collapse to
//     one medium; two different sticks answer different paths, so two sticks
//     flashed with the SAME image still yield two entries.  The path is read
//     by Sse42HvInt13Probe before the menu, and the drive number comes from
//     Int13BlockIoDxe's vendor device-path node.
//
//   Native volume (ATA/SCSI/NVMe/USB stack):
//       ( EFI_BLOCK_IO_MEDIA.MediaId, UEFI device path )
//     MediaId changes when the medium behind the path changes, and the path
//     (controller, port, partition node) distinguishes two media that the
//     driver publishes independently.
//
//   A zero/unknown identity is never evidence of sameness: it never
//   suppresses.  The same medium exposed twice yields one entry per loader;
//   a loader that exists on two distinct media yields two entries.
//
//   Fallback for a BIOS whose EDD 3.0 answer carries no device path: a
//   floppy-class drive (0x00-0x7F) and a hard-disk-class drive (0x80-0xFF)
//   whose volume has the same first sector, size and partition number are the
//   same medium mapped twice.  This is the board's 0x00 + 0x80 USB-stick case.
//   The class restriction is deliberate: two sticks flashed with the same image
//   are normally both hard-disk class, and they must stay two entries.
//
typedef struct {
  EFI_HANDLE         Handle;
  EFI_FILE_PROTOCOL  *Root;
  CHAR16             Label[24];
  UINT64             Bytes;
  UINT32             MediaId;
  UINT64             PathFingerprint;
  UINT64             MediumHash;
  UINT64             ContentHash;
  UINT64             Partition;
  UINT8              Drive;
  BOOLEAN            Int13;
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
// ---------------------------------------------------------------------------
// READ-ONLY DIAGNOSTICS (v60, first real-hardware boot).
// ---------------------------------------------------------------------------
//
// The board's first boot produced two verdicts without the facts behind them:
// `hypervisor: NOT ACTIVE` and `no bootable EFI media`.  Both are decided
// before this application has any UI, so the state below is gathered once and
// then shown in three places, all read-only:
//
//   * the status block's hypervisor line (the cause, and what to do about it);
//   * the `D` detail screen (every fact, two pages);
//   * COM1, prefixed `SSE42HV-BOOTMENU: diag`, the machine-readable copy.
//
// Nothing here writes: CPUID, a guarded rdmsr of IA32_FEATURE_CONTROL, the
// handle database, and block reads.
//
// The MSR read is guarded by CPUID.1:ECX[5] because IA32_FEATURE_CONTROL only
// exists on a CPU that reports VMX (SDM Vol. 3, 2.2.1); an unguarded rdmsr on
// hardware without it raises #GP, which this application cannot catch.
//
#define MENU_MSR_FEATURE_CONTROL  0x0000003Au
//
// Every EFI_BLOCK_IO handle the firmware publishes is described on the media
// page, not just the first eight.  The page is line-paged, so the cap that
// matters is the screen's height, not a hidden array bound; this bound is only
// the backing store and an exceeded one is reported by name (see the BLOCKS
// line in DiagBuildLines), never silently truncated.
//
#define MENU_DIAG_BLOCK_MAX       32
#define MENU_DIAG_VOL_MAX         8
//
// Int13BlockIoDxe names its block device with this vendor device-path node and
// one drive-number byte, which is what lets the media page print `Int13(80)`
// instead of ConvertDevicePathToText()'s `VenHw(...)` for the BIOS view.
//
#define MENU_DIAG_INT13_DP_GUID \
  { 0x6f2a9c14, 0x3b7d, 0x4e58, { 0x9a, 0x61, 0x2c, 0x84, 0x7f, 0x05, 0xd3, 0x11 } }
//
// One row per SimpleFileSystem handle OpenVolumes() saw, with the device path
// text and the OpenVolume() status.  This is the record that answers "did the
// firmware publish a file system and our own code reject it?".
//
#define MENU_DIAG_SFS_MAX         8

typedef struct {
  BOOLEAN     Present;
  CHAR8       Path[96];
  EFI_STATUS  OpenStatus;
  BOOLEAN     Opened;
} MENU_DIAG_SFS;
#define MENU_DIAG_LINE_MAX        128
#define MENU_DIAG_PAGE_ROWS       21

typedef struct {
  UINT32        Bit;
  CONST CHAR8   *Name;
} MENU_DIAG_BIT;

typedef struct {
  UINTN      Handle;
  EFI_HANDLE EfiHandle;
  BOOLEAN  Present;
  BOOLEAN  HasSfs;
  BOOLEAN  ReadOnly;
  BOOLEAN  Removable;
  BOOLEAN  LogicalPartition;
  BOOLEAN  ReadOk;                     // LBA 0 read succeeded
  BOOLEAN  MbrSignature;               // 0x55AA at offset 510 of sector 0
  BOOLEAN  IsInt13;                    // producer is Int13BlockIoDxe
  BOOLEAN  HasDiskIo;                  // DiskIo is on this handle too
  BOOLEAN  CachedRead;                 // data is the pre-[U] snapshot, not a live read
  UINT8    Drive;                      // INT13 drive number, or 0xFF
  UINT8    Part0Type;                  // first valid MBR entry, type byte
  UINT8    Part0Boot;                  // first valid MBR entry, boot-flag byte
  UINT8    First4[4];                  // sector 0 bytes 0..3, when ReadOk
  UINT32   BlockSize;
  UINT32   MediaId;
  UINT64   LastBlock;
  UINT64   ParentPathFp;               // device path up to the partition node
  UINT32   Part0Start;                 // first valid MBR entry, start LBA
  UINT32   Part0Count;                 // first valid MBR entry, sector count
  EFI_STATUS ReadStatus;               // ReadBlocks(LBA 0) status
  UINT8    Table;                      // 0 none, 1 MBR, 2 GPT, 3 whole-volume FAT
  UINTN    Partitions;
  UINTN    Volumes;
  UINTN    Loaders;
  CHAR8    Producer[56];               // Int13(80), or the compact device path
  CHAR8    Note[40];
} MENU_DIAG_BLOCK;

typedef struct {
  UINTN    BlockIndex;
  UINT32   Partition;
  BOOLEAN  Fat32;
  BOOLEAN  Fat16;
  BOOLEAN  EfiDir;
  BOOLEAN  BootDir;
  BOOLEAN  Loader;
  BOOLEAN  EspType;                    // GPT type GUID is the EFI System Partition
  BOOLEAN  FromPartition;              // recorded from the partition handle
  UINT64   BaseLba;                    // absolute first sector of the volume
  UINT64   ParentPathFp;               // its block's medium-level device path
  UINT64   MediumHash;                 // INT13 EDD path hash, 0 when native
  CHAR8    Label[12];
  UINT64   Bytes;
  CHAR8    Note[40];
} MENU_DIAG_VOL;

typedef struct {
  BOOLEAN  Cpuid1;
  UINT32   MaxLeaf;
  UINT32   Ecx;
  UINT32   Edx;
  UINT32   Family;
  UINT32   Model;
  UINT32   Stepping;
  BOOLEAN  Vmx;
  BOOLEAN  FeatureControlRead;
  UINT64   FeatureControl;
  CHAR8    Brand[52];
  //
  // The GUEST's CPUID.01H:ECX, as published by the driver
  // (Sse42HvCpuidEvidence.h).  Valid is FALSE both when the driver has not
  // published it and when the record failed validation; the page must not
  // print a word it cannot attribute.  The menu's own Ecx above is the HOST
  // word and is never presented as the guest's.
  //
  BOOLEAN  GuestValid;
  UINT32   GuestEcx;
  UINT32   GuestHostEcx;
} MENU_DIAG_CPU;

typedef struct {
  UINTN            SfsHandles;
  UINTN            BlockHandles;
  UINTN            BlockSkipped;
  UINTN            DiskHandles;
  UINTN            PartitionHandles;
  UINTN            PciIoHandles;
  UINTN            BlockInt13;
  UINTN            BlockUsb;
  UINTN            BlockAta;
  UINTN            BlockOther;
  UINT8            Mask1d;
  BOOLEAN          Mask1dValid;
  UINTN            OpenedCount;
  UINTN            SfsRejected;
  UINTN            Entries;
  UINTN            Blocks;
  UINTN            LiveRows;    // rows produced by the live handle walk
  UINTN            CachedRows;  // pre-[U] Int13 rows appended because the handle is gone
  UINTN            Gather;      // gather sequence; a new number proves a fresh walk
  UINTN            Volumes;
  UINTN            Fat32;
  UINTN            Fat16;
  UINTN            LoaderVolumes;
  UINTN            UnboundLoaders;
  MENU_DIAG_BLOCK  Block[MENU_DIAG_BLOCK_MAX];
  MENU_DIAG_VOL    Vol[MENU_DIAG_VOL_MAX];
  MENU_DIAG_SFS    Sfs[MENU_DIAG_SFS_MAX];
  CHAR8            Verdict[32];
  CHAR8            EmptyStatus[MENU_COLS + 1];
} MENU_DIAG_MEDIA;

typedef struct {
  BOOLEAN     Attempted;
  BOOLEAN     Loaded;
  EFI_STATUS  Status;
  CHAR8       Stage[24];
  CHAR8       Reason[96];
} MENU_DIAG_DRIVER;

//
// A parsed FAT32/FAT16 boot sector, with the device it came from.  Every field
// is validated in DiagFatParse() before a directory read uses it, so a
// non-FAT sector cannot turn into an out-of-range LBA.
//
typedef struct {
  EFI_BLOCK_IO_PROTOCOL  *Bio;
  UINT64                 BaseLba;
  BOOLEAN                Valid;
  BOOLEAN                Fat32;
  BOOLEAN                Fat16;
  UINT32                 BytesPerSector;
  UINT32                 SectorsPerCluster;
  UINT32                 ReservedSectors;
  UINT32                 NumFats;
  UINT32                 SectorsPerFat;
  UINT32                 TotalSectors;
  UINT32                 RootCluster;
  UINT32                 ClusterCount;
  UINT64                 DataStart;
  CHAR8                  Label[12];
  CHAR8                  Invalid[40];
} MENU_DIAG_FAT;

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
//
// The loaded image's own MEDIUM IDENTITY, the same (device path, MediaId) pair
// MENU_VOLUME carries.  IsSelf()'s byte comparison is only allowed to skip a
// loader on the SAME medium: two sticks flashed with the same release image are
// byte-identical, and skipping the second one as "self" is how the second stick
// became unbootable from the menu.
//
STATIC UINT64       mSelfPathFingerprint;
STATIC UINT32       mSelfMediaId;
//
// Set once the graphical table geometry has been written to the COM1 marker
// stream; a rescan clears it because the labels and sizes may have changed.
//
STATIC BOOLEAN      mGfxTableLogged;
STATIC UINT8        mSelfHead[512];

//
// ---------------------------------------------------------------------------
// MEASUREMENT (2026-12-11, the board's "over a minute in the loader").
// ---------------------------------------------------------------------------
//
// The board spends more than a minute between the firmware starting this
// application and the menu appearing, and the user attributes it to device
// scanning.  A number is needed, not an attribution: every stage below logs its
// own milliseconds, and every direct EFI_BLOCK_IO read is counted, so the
// report can say which of OUR stages owns the time and which calls the
// firmware's INT 13h/SMM path.
//
// The clock is the TSC, calibrated against gBS->Stall(10 ms) once.  The TSC is
// read-only and, on every CPU this image supports (Core 2 and later), it runs
// at a constant rate across the firmware's use.  A machine whose TSC is not
// usable reports 0 ms rather than a plausible-looking wrong number.
//
STATIC UINT64       mMenuTscPerMs;
STATIC UINT64       mBlockReads;
STATIC UINT64       mBlockReadBytes;
STATIC UINTN        mVolumeDuplicates;
STATIC UINTN        mVolumeSkippedDead;
//
// TRUE from the moment this application starts scanning until the entry list
// is complete.  The status row uses it to say the menu is WORKING instead of
// showing an empty table with a countdown, and RunMenu uses it to refuse to
// arm the timer while anything is still populating.
//
STATIC BOOLEAN      mEnumerating;
STATIC CHAR8        mProgressWhat[48];
STATIC UINTN        mProgressVolumes;
STATIC UINTN        mProgressEntries;

STATIC VOID        MenuClockInit (VOID);
STATIC UINT64      MenuClockMs (VOID);
STATIC UINT32      MenuElapsedMs (IN UINT64 StartMs);
STATIC UINT64      MenuHash (IN CONST VOID *Buffer, IN UINTN Length, IN UINT64 Seed);
STATIC BOOLEAN     MenuHandleIsInt13 (IN EFI_HANDLE Handle, OUT UINT8 *Drive);
STATIC EFI_STATUS  MenuReadBlock (IN EFI_BLOCK_IO_PROTOCOL *BlockIo, IN UINT64 Lba, OUT UINT8 *Buffer);
STATIC VOID        PaintProgress (IN CONST CHAR8 *What, IN UINTN Volumes, IN UINTN Entries);


//
// The read-only diagnosis of this boot.  One instance of each: the CPU facts
// cannot change, the media facts are refreshed by every enumeration/rescan, and
// the driver status is the answer StartHypervisor() got.
//
STATIC MENU_DIAG_CPU      mDiagCpu;
STATIC MENU_DIAG_MEDIA    mDiagMedia;
//
// The media facts as they were BEFORE [U] claimed the USB controllers.  After
// the claim the BIOS's INT 13h USB path is dead: a live ReadBlocks() through an
// Int13 BlockIo can hang the firmware (Bochs' SeaBIOS spins forever) or return
// an error, which would cost the page the BIOS view it is supposed to compare
// against.  The pre-claim block records are kept here and re-used for Int13
// handles after the claim, so both views stay on one page.
//
STATIC MENU_DIAG_MEDIA    mDiagPreClaim;
STATIC BOOLEAN            mDiagPreClaimValid;
STATIC BOOLEAN            mDiagNativeClaimed;
STATIC MENU_DIAG_DRIVER   mDiagDriver;
//
// The driver's own refusal record, when it published one.  Read-only; the
// record lives in runtime pool the driver allocated, so it is still valid
// after StartImage() unloaded the driver image.
//
STATIC CONST SSE42HV_REFUSAL  *mDiagRefusal;
STATIC BOOLEAN                 mDiagRefusalSeen;
STATIC CHAR8                   mDiagRefusalLine1[96];
STATIC CHAR8                   mDiagRefusalLine2[96];
STATIC CHAR8              mDiagBannerGfx[96];
STATIC CHAR8              mDiagBannerShort[MENU_COLS + 1];
STATIC CHAR8              mDiagCause[48];
STATIC CHAR8              mDiagCauseText[96];
STATIC CHAR8              mDiagMsrText[MENU_COLS + 1];
STATIC CHAR8              mDiagAction1[MENU_COLS + 1];
STATIC CHAR8              mDiagAction2[MENU_COLS + 1];
STATIC UINT8              mDiagSector[4096];
STATIC CHAR8              mDiagLines[MENU_DIAG_LINE_MAX][MENU_COLS + 1];
STATIC UINT8              mDiagLineStyle[MENU_DIAG_LINE_MAX];
STATIC UINTN              mDiagLineCount;

//
// The hypervisor-required gate (v60): a guest is never started while the
// driver has not installed its protocol.  `O` then `Y` is the deliberate
// override; it is per-menu-session state, never persisted, and it is cleared
// by any other key, by a rescan and by the timeout path.
//
STATIC BOOLEAN            mGateOverrideArmed;

//
// Persistent configuration (C on the menu).  Loaded from the volume this
// application was loaded from; Timeout is in seconds and 0 means "wait for a
// key".  DefaultEntry is kept as the text the file had so the screen can show
// a name as well as a number; mConfigDefaultIndex is the resolved 1-based
// entry, 0 when nothing has been resolved yet.
//
STATIC UINTN        mConfigTimeout;
STATIC CHAR16       mConfigDefaultText[MENU_CONFIG_VALUE_MAX];
STATIC UINTN        mConfigDefaultIndex;
STATIC BOOLEAN      mConfigLoaded;
STATIC BOOLEAN      mConfigFromOld;
STATIC BOOLEAN      mConfigWritable;
STATIC CHAR8        mConfigNote[96];
STATIC CHAR16       mSelfVolumeLabel[24];

//
// Bypassed boot chain: our other ESP files are present but
// \EFI\BOOT\BOOTX64.EFI is not the file this menu is running from.  The
// per-entry flag is what keeps the timeout from silently booting one.
//
STATIC BOOLEAN      mEntryBypassed[MENU_MAX_ENTRIES];
STATIC UINTN        mBypassCount;
STATIC BOOLEAN      mSelfBypassed;
STATIC CHAR8        mBypassDetail[96];
STATIC CHAR16       mBypassVolume[24];

STATIC EFI_HANDLE                       mImageHandle;
STATIC EFI_LOADED_IMAGE_PROTOCOL        *mSelfImage;
STATIC EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *mConOut;
STATIC EFI_SIMPLE_TEXT_INPUT_PROTOCOL   *mConIn;
STATIC BOOLEAN                          mConOutUsable;
STATIC BOOLEAN                          mGfxOwnedBySupport;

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
EnumerateEntries (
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

STATIC
VOID
ConfigLoad (
  VOID
  );

STATIC
VOID
ConfigResolveDefault (
  VOID
  );

STATIC
BOOLEAN
ConfigSave (
  OUT EFI_STATUS  *StatusOut
  );

STATIC
VOID
ScanForBypass (
  VOID
  );

STATIC
VOID
ShowSettings (
  VOID
  );

STATIC
VOID
ShowDiagnostics (
  VOID
  );

STATIC
VOID
DiagGatherCpu (
  VOID
  );

STATIC
VOID
DiagGatherMedia (
  VOID
  );

STATIC
VOID
DiagGatherDriverRefusal (
  VOID
  );

STATIC
VOID
DiagBuildVerdict (
  VOID
  );

STATIC
CONST CHAR8 *
DiagEmptyStatus (
  VOID
  );

STATIC
VOID
SettingsBuildScreen (
  VOID
  );

STATIC
UINTN
AutoBootEntry (
  VOID
  );

/**
  TEST BUILD ONLY (-DSSE42HV_BOOTMENU_SERIAL_INIT=1): bring the machine-readable
  log port up as 115200 8N1.  The firmware initialises COM1 (its debug port)
  and COM2 (its terminal console) for the menu's normal port choice; a rig that
  moves LogLine to an unused 16550 (COM3 on 0x3E8) finds it at its reset line
  control of 5 data bits, which truncates every ASCII byte.  This programs the
  standard divisor and frame once.

  NEVER DEFINED IN A SHIPPED BUILD (2026-12-13, first-hardware-run gaps): the
  menu runs inside the firmware's UEFI environment, and COM1 may be the port
  the firmware's own console/terminal driver is using.  Re-programming its
  divisor would break that console; the runbook therefore treats the menu's
  COM1 rows as a BEST-EFFORT mirror, not as a capture target.  The driver's
  COM2 line is self-programmed (Sse42HvSerialLib) and is the authoritative
  capture.  Do not remove this #if and call it unconditionally to "fix" COM1:
  that trades a readable extra channel for a possibly broken firmware console.
**/
#if defined(SSE42HV_BOOTMENU_SERIAL_INIT)
STATIC
VOID
SerialInit (
  VOID
  )
{
  IoWrite8 (MENU_COM1_BASE + 3, 0x80);   // DLAB: next two writes are the divisor
  IoWrite8 (MENU_COM1_BASE + 0, 0x01);   // divisor 1 = 115200
  IoWrite8 (MENU_COM1_BASE + 1, 0x00);
  IoWrite8 (MENU_COM1_BASE + 3, 0x03);   // 8 data bits, no parity, one stop
  IoWrite8 (MENU_COM1_BASE + 2, 0xC7);   // FIFO enable + clear
  IoWrite8 (MENU_COM1_BASE + 4, 0x03);   // DTR + RTS
}
#endif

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

#ifdef SSE42HV_BOOTMENU_SERIAL_INIT
  //
  // TEST BUILD ONLY: the rig's port is a 16550 with the standard 115200
  // divisor, and Bochs charges 87 us of emulated time per character.  At the
  // rig's instruction rate the shipped 20,000-poll budget is shorter than one
  // character time, so a byte written into a busy THR is dropped and the
  // capture loses characters mid-line.  The larger budget is still bounded;
  // it is never used by the shipped build, whose firmware port is ready.
  //
  for (Spin = 0; Spin < 2000000; Spin++) {
#else
  for (Spin = 0; Spin < 20000; Spin++) {
#endif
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

STATIC
VOID
SetMessage (
  IN CONST CHAR8  *Format,
  ...
  );

//
// A text-mode styled run: one attribute byte per run.  VGA has one attribute
// per cell, so this expresses the same white-on-blue key bands and grey text
// the graphics run primitive draws - it is not a reduced fallback.
//
typedef struct {
  CONST CHAR8  *Text;
  UINT8        Attribute;
} MENU_TEXT_RUN;

/**
  Paint one padded row into the 0xB8000 text framebuffer.  This is the
  fallback when the firmware's ConOut is unusable, and it is the same
  mechanism the driver's VGA panic path uses.

  Attr is the VGA attribute byte for every cell of the row, so a caller can
  paint a whole-row band (the key hints are white on blue, attribute 0x1F).
**/
STATIC
VOID
VgaTextOutAttr (
  IN UINTN        Row,
  IN CONST CHAR8  *Text,
  IN UINT8        Attr
  )
{
  CHAR16  *Cell;
  UINTN   Column;

  if (Row >= MENU_ROWS) {
    return;
  }

  Cell = (CHAR16 *)(UINTN)(MENU_TEXT_BASE + Row * MENU_TEXT_STRIDE * 2);

  for (Column = 0; Column < MENU_TEXT_STRIDE; Column++) {
    //
    // The printable row is MENU_COLS wide; the last cell of the hardware row
    // is blanked so a repaint can never leave a stale character there.
    //
    Cell[Column] = (CHAR16)((Column < MENU_COLS ? (UINT8)Text[Column] : ' ') |
                            ((UINT16)Attr << 8));
  }
}

STATIC
VOID
VgaTextOut (
  IN UINTN        Row,
  IN CONST CHAR8  *Text
  )
{
  VgaTextOutAttr (Row, Text, MENU_TEXT_ATTR);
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
  for (Index = 0; Index < (UINTN)MENU_TEXT_STRIDE * MENU_ROWS; Index++) {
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
  Same as ScreenRow, but every cell of the row carries Attr, and ConOut is set
  to the matching EFI_TEXT_ATTR for the write.  Used for the supported-keys
  row(s): white on blue (VGA 0x1F), so the hints are a distinct band on the
  80x25 screen exactly as they are a distinct chip row in graphics mode.
**/
STATIC
VOID
ScreenRowAttr (
  IN UINTN        Row,
  IN CONST CHAR8  *Text,
  IN UINT8        Attr
  )
{
  UINTN  Index;

  for (Index = 0; Index < MENU_COLS; Index++) {
    mLine[Index] = (Text[Index] != '\0') ? Text[Index] : ' ';
    mWide[Index] = (CHAR16)mLine[Index];
  }

  mLine[MENU_COLS] = '\0';
  mWide[MENU_COLS] = L'\0';

  VgaTextOutAttr (Row, mLine, Attr);

  if (mConOutUsable) {
    for (Index = 0; Index < MENU_COLS; Index++) {
      if (mLine[Index] != ' ') {
        //
        // The whole 16-colour attribute byte maps onto EFI_TEXT_ATTR: the EFI
        // colour enumerators are the VGA palette indices, so foreground is the
        // low nibble and background the high one.  Mapping it explicitly is
        // what makes MENU_ALERT_ATTR (0x4F, white on red) reach a ConOut that
        // renders colours at all, instead of collapsing every non-key row to
        // light grey.
        //
        mConOut->SetAttribute (
                   mConOut,
                   EFI_TEXT_ATTR ((UINTN)(Attr & 0x0F), (UINTN)((Attr >> 4) & 0x0F))
                   );
        mConOut->SetCursorPosition (mConOut, 0, Row);
        mConOut->OutputString (mConOut, mWide);
        mConOut->SetAttribute (mConOut, EFI_TEXT_ATTR (EFI_LIGHTGRAY, EFI_BLACK));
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

/**
  Write a styled row: each run's characters get that run's attribute byte, and
  the rest of the 80-column row is blanked with the console attribute.  This is
  the text-mode counterpart of Sse42HvBootGfxDrawTextRuns - the same visual
  contract (key words white on blue, surrounding text on black) expressed the
  only way a text mode can express it, one attribute per cell.
**/
STATIC
VOID
VgaTextOutRuns (
  IN UINTN                Row,
  IN CONST MENU_TEXT_RUN  *Runs,
  IN UINTN                Count
  )
{
  CHAR16  *Cell;
  UINTN   Column;
  UINTN   Index;
  UINTN   Char;

  if (Row >= MENU_ROWS) {
    return;
  }

  Cell = (CHAR16 *)(UINTN)(MENU_TEXT_BASE + Row * MENU_TEXT_STRIDE * 2);

  for (Column = 0; Column < MENU_TEXT_STRIDE; Column++) {
    Cell[Column] = (CHAR16)(' ' | ((UINT16)MENU_TEXT_ATTR << 8));
  }

  Column = 0;
  for (Index = 0; (Index < Count) && (Runs[Index].Text != NULL); Index++) {
    for (Char = 0; (Runs[Index].Text[Char] != '\0') && (Column < MENU_COLS);
         Char++, Column++) {
      Cell[Column] = (CHAR16)((UINT8)Runs[Index].Text[Char] |
                              ((UINT16)Runs[Index].Attribute << 8));
    }
  }
}

STATIC
VOID
ScreenRowRuns (
  IN UINTN                Row,
  IN CONST MENU_TEXT_RUN  *Runs,
  IN UINTN                Count
  )
{
  UINTN  Column;
  UINTN  Index;
  UINTN  Char;

  VgaTextOutRuns (Row, Runs, Count);

  if (!mConOutUsable) {
    return;
  }

  //
  // ConOut has no per-cell attribute: write each run with its own attribute at
  // its own column.  That reproduces the VGA look on a graphical console and
  // is harmless on a serial terminal (which ignores colours).
  //
  Column = 0;
  for (Index = 0; (Index < Count) && (Runs[Index].Text != NULL); Index++) {
    for (Char = 0; Runs[Index].Text[Char] != '\0'; Char++) {
      mWide[Char] = (CHAR16)Runs[Index].Text[Char];
    }
    mWide[Char] = L'\0';
    if (Char == 0) {
      continue;
    }
    mConOut->SetCursorPosition (mConOut, Column, Row);
    mConOut->SetAttribute (mConOut, Runs[Index].Attribute);
    mConOut->OutputString (mConOut, mWide);
    Column += Char;
  }

  mConOut->SetAttribute (mConOut, EFI_TEXT_ATTR (EFI_LIGHTGRAY, EFI_BLACK));
}

/**
  Paint a centred text row: the string is padded on the left by half the spare
  columns, so the 80x25 fallback centres the countdown and the two footer lines
  exactly as the graphics page centres them by measurement.
**/
STATIC
VOID
PaintCenteredRow (
  IN UINTN        Row,
  IN CONST CHAR8  *Text,
  IN UINT8        Attr
  )
{
  CHAR8  Buffer[MENU_COLS + 1];
  UINTN  Length;
  UINTN  Pad;
  UINTN  Index;

  Length = 0;
  while ((Text[Length] != '\0') && (Length < MENU_COLS)) {
    Length++;
  }

  Pad = (MENU_COLS - Length) / 2u;
  for (Index = 0; Index < Pad; Index++) {
    Buffer[Index] = ' ';
  }
  for (Index = 0; Index < Length; Index++) {
    Buffer[Pad + Index] = Text[Index];
  }
  Buffer[Pad + Length] = '\0';

  ScreenRowAttr (Row, Buffer, Attr);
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
  Read the identity of one volume: the FAT label for the column, the byte size
  and MediaId from the block device, the handle's device path, and - for a
  volume published by the BIOS - the EDD 3.0 device-path hash the INT13 probe
  recorded for its drive number.

    PathFingerprint  FNV-1a over the whole UEFI device path (producer leaf,
                     drive number and partition node included).
    MediumHash       FNV-1a over the BIOS's EDD 3.0 device path for an INT13
                     volume, 0 otherwise.  This is the BIOS's physical identity:
                     two drive numbers aliasing one stick answer the same path.
    MediaId          EFI_BLOCK_IO_MEDIA.MediaId, which the block driver bumps
                     when the medium behind the path changes.
    ContentHash      first sector + size + partition, used ONLY by the
                     cross-drive-class alias fallback in MENU_VOLUME when no
                     EDD path is available.

  The medium identity (see MENU_VOLUME) is (MediumHash, Partition) for an INT13
  volume and (PathFingerprint, MediaId) for a native one.  It is explicitly not
  the label: "SSE42HV" is the release stick's label, so a label test would merge
  every stick flashed with the same image.

  Every read is optional: a volume whose BlockIo cannot be read still gets a
  usable "VOLn" label and a zero size.  An unknown identity never suppresses.
**/
STATIC
VOID
VolumeIdentity (
  IN  EFI_HANDLE  Handle,
  IN  UINTN       Index,
  OUT CHAR16      *Label,
  OUT UINT64      *Bytes,
  OUT UINT32      *MediaId,
  OUT UINT64      *PathFingerprint,
  OUT UINT64      *MediumHash,
  OUT UINT64      *ContentHash,
  OUT UINT64      *Partition,
  OUT UINT8       *DriveOut,
  OUT BOOLEAN     *Int13
  )
{
  EFI_BLOCK_IO_PROTOCOL     *BlockIo;
  EFI_DEVICE_PATH_PROTOCOL  *Node;
  UINT64                    Fold[2];
  UINT8                     Drive;
  UINTN                     PartitionNumber;
  UINTN                     Cell;
  UINTN                     PathSize;
  CHAR8                     Ascii[12];

  *Bytes           = 0;
  *MediaId         = 0;
  *PathFingerprint = 0;
  *MediumHash      = 0;
  *ContentHash     = 0;
  *Partition       = 0;
  *DriveOut        = 0;
  *Int13           = FALSE;
  PartitionNumber  = 0;
  Drive            = 0;

  *Int13 = MenuHandleIsInt13 (Handle, &Drive);
  *DriveOut = Drive;

  Node = DevicePathFromHandle (Handle);
  if (Node != NULL) {
    PathSize = GetDevicePathSize (Node);
    if (PathSize != 0) {
      *PathFingerprint = MenuHash (Node, PathSize, 0);
    }

    for ( ; !IsDevicePathEnd (Node); Node = NextDevicePathNode (Node)) {
      if ((DevicePathType (Node) == MEDIA_DEVICE_PATH) &&
          (DevicePathSubType (Node) == MENU_MEDIA_HARDDRIVE_DP))
      {
        PartitionNumber = ((HARDDRIVE_DEVICE_PATH *)Node)->PartitionNumber;
        break;
      }
    }
  }

  *Partition = PartitionNumber;

  //
  // The BIOS's own physical path for this drive number.  The probe ran before
  // this function, so an INT13 volume can be identified by the medium, not by
  // its drive number: drive 0x80 and drive 0x00 aliasing one stick carry the
  // same EDD path and collapse; two different sticks do not.
  //
  if (*Int13) {
    *MediumHash = Int13ProbeMediaHash (Drive);
  }

  AsciiSPrint (Ascii, sizeof (Ascii), "VOL%d", (UINT32)Index);

  BlockIo = NULL;
  if (!EFI_ERROR (gBS->HandleProtocol (Handle, &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo)) &&
      (BlockIo != NULL) && (BlockIo->Media != NULL) &&
      (BlockIo->Media->BlockSize >= 512) && (BlockIo->Media->BlockSize <= sizeof (mSector)))
  {
    *Bytes   = MultU64x64 (
                 (UINT64)BlockIo->Media->LastBlock + 1,
                 (UINT64)BlockIo->Media->BlockSize
                 );
    *MediaId = BlockIo->Media->MediaId;

    ZeroMem (mSector, sizeof (mSector));
    if (!EFI_ERROR (MenuReadBlock (BlockIo, 0, mSector))) {
      //
      // Weak identity used only by the cross-drive-class alias fallback (see
      // MENU_VOLUME): the volume's own first sector, size and partition.  It is
      // deliberately not the label.  It is never consulted when the BIOS gave
      // an EDD device path.
      //
      Fold[0]      = *Bytes;
      Fold[1]      = *Partition;
      *ContentHash = MenuHash (mSector, 512, 0);
      *ContentHash = MenuHash (Fold, sizeof (Fold), *ContentHash);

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

  if (PartitionNumber != 0) {
    UnicodeSPrint (Label, 24 * sizeof (CHAR16), L"%a hd%dp%d", Ascii, (UINT32)Index, (UINT32)PartitionNumber);
  } else {
    UnicodeSPrint (Label, 24 * sizeof (CHAR16), L"%a hd%d", Ascii, (UINT32)Index);
  }
}

/**
  The label-only form used by RemountVolumes(), which names the volume in its
  log line before the driver is stopped.  The identity fields are discarded.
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
  UINT32   MediaId;
  UINT64   PathFingerprint;
  UINT64   MediumHash;
  UINT64   ContentHash;
  UINT64   Partition;
  UINT8    Drive;
  BOOLEAN  Int13;

  VolumeIdentity (
    Handle,
    Index,
    Label,
    Bytes,
    &MediaId,
    &PathFingerprint,
    &MediumHash,
    &ContentHash,
    &Partition,
    &Drive,
    &Int13
    );
}


/**
  Count the handles that publish Guid.  Returns 0 when the handle database
  cannot be listed - the caller logs the individual counts, and "0" here means
  "none found" for a count, never a crash.
**/
STATIC
UINTN
CountHandles (
  IN EFI_GUID  *Guid
  )
{
  EFI_HANDLE  *Handles;
  UINTN       Count;

  Handles = NULL;
  Count   = 0;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, Guid, NULL, &Count, &Handles))) {
    return 0;
  }

  FreePool (Handles);
  return Count;
}

/**
  Copy a device path to printable ASCII for the VOLDIAG lines.  A path that
  does not convert is reported as "(no device path)" instead of an empty string,
  so a rejected volume can never look like a handle with no path.
**/
STATIC
VOID
DiagDevicePathText (
  IN  EFI_HANDLE  Handle,
  OUT CHAR8       *Text,
  IN  UINTN       Size
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *Node;
  CHAR16                    *Wide;
  UINTN                     Index;

  Node = DevicePathFromHandle (Handle);
  if (Node == NULL) {
    AsciiSPrint (Text, Size, "(no device path)");
    return;
  }

  Wide = ConvertDevicePathToText (Node, FALSE, FALSE);
  if (Wide == NULL) {
    AsciiSPrint (Text, Size, "(unprintable device path)");
    return;
  }

  for (Index = 0; (Index + 1 < Size) && (Wide[Index] != L'\0'); Index++) {
    Text[Index] = (Wide[Index] < 0x80) ? (CHAR8) Wide[Index] : '?';
  }
  Text[Index] = '\0';
  FreePool (Wide);
}

//
// Int13BlockIoDxe's own device-path node; the drive number is the one byte the
// vendor node carries after its GUID.  Comparing the GUID is what lets the
// media page name the BIOS view `Int13(80)` instead of the generic
// `VenHw(6F2A9C14-...)` ConvertDevicePathToText() produces for it.
//
STATIC CONST EFI_GUID  mDiagInt13Guid = MENU_DIAG_INT13_DP_GUID;

/**
  Append one device-path segment to Out, with a '/' separator when Out already
  holds one.  A segment that would not fit is dropped rather than truncating a
  path mid-node, so the printed form is always a prefix of whole segments.
**/
STATIC
VOID
DiagPathAppend (
  IN OUT CHAR8        *Out,
  IN     UINTN        Size,
  IN     CONST CHAR8  *Text
  )
{
  UINTN  Length;
  UINTN  Add;
  UINTN  Index;

  Length = AsciiStrLen (Out);
  Add    = AsciiStrLen (Text);
  if (Length + Add + 2 > Size) {
    return;
  }

  if (Length != 0) {
    Out[Length++] = '/';
  }

  for (Index = 0; Index < Add; Index++) {
    Out[Length + Index] = Text[Index];
  }

  Out[Length + Add] = '\0';
}

/**
  Name the producer of one EFI_BLOCK_IO handle in the same shape the operator
  reads in the USB diagnostic: `Int13(80)` for the BIOS's INT 13h path,
  `PciRoot/Pci(1D,0)/USB(1,0)` for the native mass-storage path, and
  `PciRoot/Pci(1F,2)/Ata(0)` for the internal ATA path.  The path is walked
  read-only and only the nodes that identify the chain are kept.

  IsInt13 is the classification the page uses to compare the two views of one
  physical medium: exactly one side of that comparison is the BIOS's.
**/
STATIC
VOID
DiagBlockProducer (
  IN  EFI_HANDLE  Handle,
  OUT CHAR8       *Out,
  IN  UINTN       Size,
  OUT BOOLEAN     *IsInt13
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *Node;
  VENDOR_DEVICE_PATH        *Vendor;
  PCI_DEVICE_PATH           *Pci;
  USB_DEVICE_PATH           *Usb;
  ATAPI_DEVICE_PATH         *Atapi;
  SATA_DEVICE_PATH          *Sata;
  SCSI_DEVICE_PATH          *Scsi;
  HARDDRIVE_DEVICE_PATH     *Hd;
  CHAR8                     Piece[48];
  UINTN                     Guard;
  UINTN                     Length;

  Out[0]    = '\0';
  *IsInt13  = FALSE;

  Node = DevicePathFromHandle (Handle);
  if (Node == NULL) {
    AsciiSPrint (Out, Size, "(no path)");
    return;
  }

  for (Guard = 0; (Guard < 32) && !IsDevicePathEnd (Node); Guard++) {
    Length = DevicePathNodeLength (Node);
    if (Length < sizeof (EFI_DEVICE_PATH_PROTOCOL)) {
      break;
    }

    if ((DevicePathType (Node) == HARDWARE_DEVICE_PATH) &&
        (DevicePathSubType (Node) == HW_VENDOR_DP) &&
        (Length >= sizeof (VENDOR_DEVICE_PATH) + 1))
    {
      Vendor = (VENDOR_DEVICE_PATH *) Node;
      if (CompareGuid (&Vendor->Guid, &mDiagInt13Guid)) {
        AsciiSPrint (
          Piece,
          sizeof (Piece),
          "Int13(%02x)",
          (UINT32) *((UINT8 *) Vendor + sizeof (VENDOR_DEVICE_PATH))
          );
        AsciiSPrint (Out, Size, "%a", Piece);
        *IsInt13 = TRUE;
        return;
      }
    } else if (DevicePathType (Node) == ACPI_DEVICE_PATH) {
      //
      // The PCI root bridge is the only ACPI node these block paths carry;
      // print the shape the diagnostics documents use (`PciRoot`).
      //
      if ((DevicePathSubType (Node) == ACPI_DP) && (Out[0] == '\0')) {
        DiagPathAppend (Out, Size, "PciRoot");
      }
    } else if ((DevicePathType (Node) == HARDWARE_DEVICE_PATH) &&
               (DevicePathSubType (Node) == HW_PCI_DP))
    {
      Pci = (PCI_DEVICE_PATH *) Node;
      AsciiSPrint (
        Piece,
        sizeof (Piece),
        "Pci(%x,%x)",
        (UINT32) Pci->Device,
        (UINT32) Pci->Function
        );
      DiagPathAppend (Out, Size, Piece);
    } else if (DevicePathType (Node) == MESSAGING_DEVICE_PATH) {
      switch (DevicePathSubType (Node)) {
      case MSG_USB_DP:
        Usb = (USB_DEVICE_PATH *) Node;
        AsciiSPrint (
          Piece,
          sizeof (Piece),
          "USB(%x,%x)",
          (UINT32) Usb->ParentPortNumber,
          (UINT32) Usb->InterfaceNumber
          );
        DiagPathAppend (Out, Size, Piece);
        break;

      case MSG_ATAPI_DP:
        Atapi = (ATAPI_DEVICE_PATH *) Node;
        AsciiSPrint (
          Piece,
          sizeof (Piece),
          "Ata(%x,%x)",
          (UINT32) Atapi->PrimarySecondary,
          (UINT32) Atapi->SlaveMaster
          );
        DiagPathAppend (Out, Size, Piece);
        break;

      case MSG_SATA_DP:
        Sata = (SATA_DEVICE_PATH *) Node;
        AsciiSPrint (Piece, sizeof (Piece), "Sata(%x)", (UINT32) Sata->HBAPortNumber);
        DiagPathAppend (Out, Size, Piece);
        break;

      case MSG_SCSI_DP:
        Scsi = (SCSI_DEVICE_PATH *) Node;
        AsciiSPrint (
          Piece,
          sizeof (Piece),
          "Scsi(%x,%x)",
          (UINT32) Scsi->Pun,
          (UINT32) Scsi->Lun
          );
        DiagPathAppend (Out, Size, Piece);
        break;

      default:
        break;
      }
    } else if ((DevicePathType (Node) == MEDIA_DEVICE_PATH) &&
               (DevicePathSubType (Node) == MEDIA_HARDDRIVE_DP))
    {
      Hd = (HARDDRIVE_DEVICE_PATH *) Node;
      AsciiSPrint (Piece, sizeof (Piece), "HD(%x)", (UINT32) Hd->PartitionNumber);
      DiagPathAppend (Out, Size, Piece);
    }

    Node = NextDevicePathNode (Node);
  }

  if (Out[0] == '\0') {
    AsciiSPrint (Out, Size, "(unknown path)");
  }
}

/**
  Calibrate the TSC against gBS->Stall(10 ms).  Called once, before the first
  timed stage.  A TSC that cannot be calibrated leaves mMenuTscPerMs == 0 and
  every stage then logs 0 ms instead of a made-up number.
**/
STATIC
VOID
MenuClockInit (
  VOID
  )
{
  UINT64  Start;
  UINT64  End;

  if (mMenuTscPerMs != 0) {
    return;
  }

  Start = AsmReadTsc ();
  gBS->Stall (10 * 1000);
  End = AsmReadTsc ();
  if (End > Start) {
    mMenuTscPerMs = (End - Start) / 10;
  }

  LogLine (
    "SSE42HV-BOOTMENU: clock tsc_per_ms=%d",
    mMenuTscPerMs
    );
}

STATIC
UINT64
MenuClockMs (
  VOID
  )
{
  if (mMenuTscPerMs == 0) {
    return 0;
  }

  return AsmReadTsc () / mMenuTscPerMs;
}

STATIC
UINT32
MenuElapsedMs (
  IN UINT64  StartMs
  )
{
  UINT64  Now;

  if (mMenuTscPerMs == 0) {
    return 0;
  }

  Now = MenuClockMs ();
  if (Now < StartMs) {
    return 0;
  }

  return (UINT32)(Now - StartMs);
}

/**
  FNV-1a over a buffer.  Used for the media identity: a 64-bit value with no
  allocation, no floating point and the same result on the board and in Bochs.
**/
STATIC
UINT64
MenuHash (
  IN CONST VOID  *Buffer,
  IN UINTN       Length,
  IN UINT64      Seed
  )
{
  CONST UINT8  *Bytes;
  UINT64       Hash;
  UINTN        Index;

  Bytes = (CONST UINT8 *) Buffer;
  Hash  = (Seed != 0) ? Seed : 0xcbf29ce484222325ULL;
  for (Index = 0; Index < Length; Index++) {
    Hash ^= Bytes[Index];
    Hash *= 0x100000001b3ULL;
  }

  return Hash;
}

/**
  Is this handle a block device published by Int13BlockIoDxe, and which BIOS
  drive number does it carry?  The vendor node is the driver's own device path
  (see MENU_DIAG_INT13_DP_GUID); it is the only producer this menu must be able
  to name, because after [U] its reads go through a BIOS path the native stack
  has just taken away.
**/
STATIC
BOOLEAN
MenuHandleIsInt13 (
  IN  EFI_HANDLE  Handle,
  OUT UINT8       *Drive
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *Node;
  VENDOR_DEVICE_PATH        *Vendor;
  UINTN                     Guard;
  UINTN                     Length;

  if (Drive != NULL) {
    *Drive = 0;
  }

  Node = DevicePathFromHandle (Handle);
  for (Guard = 0; (Node != NULL) && (Guard < 32) && !IsDevicePathEnd (Node); Guard++) {
    Length = DevicePathNodeLength (Node);
    if (Length < sizeof (EFI_DEVICE_PATH_PROTOCOL)) {
      break;
    }

    if ((DevicePathType (Node) == HARDWARE_DEVICE_PATH) &&
        (DevicePathSubType (Node) == HW_VENDOR_DP) &&
        (Length >= sizeof (VENDOR_DEVICE_PATH) + 1))
    {
      Vendor = (VENDOR_DEVICE_PATH *) Node;
      if (CompareGuid (&Vendor->Guid, &mDiagInt13Guid)) {
        if (Drive != NULL) {
          *Drive = *((UINT8 *) Vendor + sizeof (VENDOR_DEVICE_PATH));
        }

        return TRUE;
      }
    }

    Node = NextDevicePathNode (Node);
  }

  return FALSE;
}

/**
  The medium-level device path of a block handle: FNV-1a over the path up to
  (not including) the MEDIA/HARDDRIVE partition node.  A whole disk and each
  of its partition handles hash the same bytes, which is what lets the [D]
  volume list show ONE row for a partition instead of the parent-disk view and
  the partition view.  Two disks / two sticks hash differently.
**/
STATIC
UINT64
DiagParentPathFp (
  IN EFI_HANDLE  Handle
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *Node;
  EFI_DEVICE_PATH_PROTOCOL  *Start;
  UINTN                     Length;

  Start = DevicePathFromHandle (Handle);
  if (Start == NULL) {
    return 0;
  }

  Length = 0;
  for (Node = Start; !IsDevicePathEnd (Node); Node = NextDevicePathNode (Node)) {
    if ((DevicePathType (Node) == MEDIA_DEVICE_PATH) &&
        (DevicePathSubType (Node) == MENU_MEDIA_HARDDRIVE_DP))
    {
      break;
    }

    Length += DevicePathNodeLength (Node);
  }

  if (Length == 0) {
    Length = GetDevicePathSize (Start);
  }

  return (Length != 0) ? MenuHash (Start, Length, 0) : 0;
}

/**
  First absolute sector of a partition handle's volume, from the MEDIA/HARDDRIVE
  device-path node.  0 for a whole disk or a superfloppy.
**/
STATIC
UINT64
DiagPartitionStart (
  IN EFI_HANDLE  Handle
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *Node;

  for (Node = DevicePathFromHandle (Handle);
       (Node != NULL) && !IsDevicePathEnd (Node);
       Node = NextDevicePathNode (Node))
  {
    if ((DevicePathType (Node) == MEDIA_DEVICE_PATH) &&
        (DevicePathSubType (Node) == MENU_MEDIA_HARDDRIVE_DP))
    {
      return ((HARDDRIVE_DEVICE_PATH *)Node)->PartitionStart;
    }
  }

  return 0;
}

/**
  Read one block through the volume's own BlockIo, counting it.  The counters
  are what turns "device scanning is slow" into "N reads of M bytes through
  this producer", which is the measurement the loader-time question needs.
**/
STATIC
EFI_STATUS
MenuReadBlock (
  IN  EFI_BLOCK_IO_PROTOCOL  *BlockIo,
  IN  UINT64                 Lba,
  OUT UINT8                  *Buffer
  )
{
  UINTN  Size;

  Size = BlockIo->Media->BlockSize;
  mBlockReads++;
  mBlockReadBytes += Size;
  return BlockIo->ReadBlocks (BlockIo, BlockIo->Media->MediaId, Lba, Size, Buffer);
}

/**
  Enumerate the firmware's volumes for the menu.

  This is the function whose silence produced the "No media found" round: when
  every OpenVolume() failed it simply returned with mVolumeCount == 0 and no
  reason.  It now records and logs, in one place, the four handle counts that
  separate the possible failures:

    block producer absent        BlockIo=0
    partition/fat never bound    BlockIo>0, Partition=0 or SimpleFs=0
    file system published but    SimpleFs>0, opened=0 (the OpenVolume status
    OUR code could not open it   and device path are named per handle)
    opened but no bootable file  opened>0, entries=0 (the self-only case)

  The VOLDIAG lines go to COM1 unconditionally; the [D] media page and the
  empty-list sentence show the same counts on screen.
**/
STATIC
VOID
OpenVolumes (
  VOID
  )
{
  EFI_HANDLE  *Handles;
  UINTN       Count;
  UINTN       Index;
  UINTN       BlockIndex;

  Handles      = NULL;
  Count        = 0;
  mVolumeCount = 0;
  ZeroMem (mDiagMedia.Sfs, sizeof (mDiagMedia.Sfs));
  mDiagMedia.SfsRejected = 0;
  mDiagMedia.PartitionHandles = 0;

  //
  // The handle counts have to be taken before the SFS walk, because they
  // describe the firmware's state, not the menu's result.
  //
  mDiagMedia.BlockHandles = CountHandles (&gEfiBlockIoProtocolGuid);
  mDiagMedia.DiskHandles  = CountHandles (&gEfiDiskIoProtocolGuid);
  mDiagMedia.SfsHandles   = CountHandles (&gEfiSimpleFileSystemProtocolGuid);

  //
  // A partition is a BlockIo handle with Media->LogicalPartition.  Counting it
  // here, without PartitionDxe's private protocol, distinguishes "the whole
  // disk was published" from "the partition driver ran".
  //
  Handles = NULL;
  Count   = 0;
  if (!EFI_ERROR (gBS->LocateHandleBuffer (
                        ByProtocol,
                        &gEfiBlockIoProtocolGuid,
                        NULL,
                        &Count,
                        &Handles
                        )))
  {
    for (BlockIndex = 0; BlockIndex < Count; BlockIndex++) {
      EFI_BLOCK_IO_PROTOCOL  *Bio;

      Bio = NULL;
      if (!EFI_ERROR (gBS->HandleProtocol (Handles[BlockIndex], &gEfiBlockIoProtocolGuid, (VOID **) &Bio)) &&
          (Bio != NULL) && (Bio->Media != NULL) && Bio->Media->LogicalPartition)
      {
        mDiagMedia.PartitionHandles++;
      }
    }
    FreePool (Handles);
  }

  LogLine (
    "SSE42HV-BOOTMENU: VOLDIAG handles: BlockIo=%d DiskIo=%d SimpleFs=%d Partition=%d",
    (UINT32) mDiagMedia.BlockHandles,
    (UINT32) mDiagMedia.DiskHandles,
    (UINT32) mDiagMedia.SfsHandles,
    (UINT32) mDiagMedia.PartitionHandles
    );

  if (mDiagMedia.SfsHandles == 0) {
    LogLine ("SSE42HV-BOOTMENU: VOLDIAG no SimpleFileSystem handle was published");
    mDiagMedia.OpenedCount = 0;
    return;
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
    LogLine ("SSE42HV-BOOTMENU: VOLDIAG SimpleFileSystem handle list failed");
    mDiagMedia.OpenedCount = 0;
    return;
  }

  mDiagMedia.SfsHandles  = Count;
  mDiagMedia.OpenedCount = 0;
  mVolumeDuplicates      = 0;
  mVolumeSkippedDead     = 0;

  for (Index = 0; Index < Count; Index++) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *SimpleFs;
    EFI_FILE_PROTOCOL                *Root;
    EFI_STATUS                       Status;
    MENU_DIAG_SFS                    *Record;
    MENU_VOLUME                      *Volume;
    UINTN                            Other;
    BOOLEAN                          Duplicate;

    SimpleFs = NULL;
    Root     = NULL;
    Record   = (Index < MENU_DIAG_SFS_MAX) ? &mDiagMedia.Sfs[Index] : NULL;

    if (Record != NULL) {
      Record->Present = TRUE;
      DiagDevicePathText (Handles[Index], Record->Path, sizeof (Record->Path));
    }

    //
    // INT13 and native USB are mutually exclusive by design: [U] takes the
    // controllers and stops the BIOS emulation.  The INT13 BlockIo HANDLES are
    // not removed, but their reads now go into a BIOS path whose USB owner is
    // gone (SeaBIOS spins forever; the board reports the path simply stops).
    // A live enumeration must therefore never mount, label or probe them after
    // the claim: they are not a second view of the medium, they are a dead one.
    // The pre-claim record stays available to the [D] page, which is the only
    // consumer allowed to show the BIOS view after [U].
    //
    if (mDiagNativeClaimed && MenuHandleIsInt13 (Handles[Index], NULL)) {
      mVolumeSkippedDead++;
      LogLine (
        "SSE42HV-BOOTMENU: VOLDIAG sfs%d skipped: Int13 block device whose BIOS path died at [U] - not in the live volume list path=%a",
        (UINT32) Index,
        (Record != NULL) ? Record->Path : "(index out of range)"
        );
      continue;
    }

    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, (VOID **) &SimpleFs)) ||
        (SimpleFs == NULL))
    {
      if (Record != NULL) {
        Record->OpenStatus = EFI_DEVICE_ERROR;
      }
      mDiagMedia.SfsRejected++;
      LogLine (
        "SSE42HV-BOOTMENU: VOLDIAG sfs%d rejected: no protocol instance path=%a",
        (UINT32) Index,
        (Record != NULL) ? Record->Path : "(index out of range)"
        );
      continue;
    }

    Status = SimpleFs->OpenVolume (SimpleFs, &Root);
    if (Record != NULL) {
      Record->OpenStatus = Status;
    }
    if (EFI_ERROR (Status) || (Root == NULL)) {
      mDiagMedia.SfsRejected++;
      LogLine (
        "SSE42HV-BOOTMENU: VOLDIAG sfs%d rejected: OpenVolume=%r path=%a",
        (UINT32) Index,
        Status,
        (Record != NULL) ? Record->Path : "(index out of range)"
        );
      continue;
    }

    if (Record != NULL) {
      Record->Opened = TRUE;
    }

    if (mVolumeCount >= MENU_MAX_VOLUMES) {
      Root->Close (Root);
      LogLine (
        "SSE42HV-BOOTMENU: VOLDIAG sfs%d opened but the menu volume table is full",
        (UINT32) Index
        );
      continue;
    }

    Volume = &mVolumes[mVolumeCount];
    ZeroMem (Volume, sizeof (*Volume));
    Volume->Handle = Handles[Index];
    Volume->Root   = Root;
    VolumeIdentity (
      Handles[Index],
      mVolumeCount,
      Volume->Label,
      &Volume->Bytes,
      &Volume->MediaId,
      &Volume->PathFingerprint,
      &Volume->MediumHash,
      &Volume->ContentHash,
      &Volume->Partition,
      &Volume->Drive,
      &Volume->Int13
      );

    //
    // ONE MEDIUM, ONE ENTRY.  The identity rule is in MENU_VOLUME:
    //
    //   INT13 volume    (MediumHash, Partition)       - the BIOS's EDD path
    //   native volume   (PathFingerprint, MediaId)    - the UEFI view
    //
    // The first test is what collapses the board's two drive numbers aliasing
    // one stick: both answer the same EDD device path, and the partition
    // number says which volume on that medium.  It is deliberately not a
    // label test (the release label is the same on every stick).
    //
    // When this BIOS answered no EDD path, the fallback accepts identical
    // volume content ONLY across drive classes (floppy-class 0x00-0x7F vs
    // hard-disk-class 0x80-0xFF): that is one USB stick mapped as both, while
    // two sticks flashed with the same image are normally both hard-disk class
    // and stay two entries.
    //
    // The second test catches duplicate SimpleFileSystem views of one native
    // block device (a re-bind, a second FAT driver).
    //
    // An unknown identity never suppresses.
    //
    Duplicate = FALSE;
    for (Other = 0; Other < mVolumeCount; Other++) {
      if ((Volume->MediumHash != 0) &&
          (mVolumes[Other].MediumHash == Volume->MediumHash) &&
          (mVolumes[Other].Partition == Volume->Partition))
      {
        Duplicate = TRUE;
        break;
      }

      if ((Volume->MediumHash == 0) && (mVolumes[Other].MediumHash == 0) &&
          Volume->Int13 && mVolumes[Other].Int13 &&
          (Volume->ContentHash != 0) &&
          (mVolumes[Other].ContentHash == Volume->ContentHash) &&
          (mVolumes[Other].Partition == Volume->Partition) &&
          ((Volume->Drive < 0x80) != (mVolumes[Other].Drive < 0x80)))
      {
        Duplicate = TRUE;
        break;
      }

      if ((Volume->PathFingerprint != 0) &&
          (mVolumes[Other].PathFingerprint == Volume->PathFingerprint) &&
          (mVolumes[Other].MediaId == Volume->MediaId))
      {
        Duplicate = TRUE;
        break;
      }
    }

    if (Duplicate) {
      mVolumeDuplicates++;
      Root->Close (Root);
      LogLine (
        "SSE42HV-BOOTMENU: volume sfs%d SUPPRESSED - same medium as volume %d "
        "(edd=0x%lx part=%d | drv=%d/%d ch=0x%lx | pathfp=0x%lx mediaid=%d; "
        "label=%s bytes=%d); one entry per medium",
        (UINT32) Index,
        (UINT32) Other,
        Volume->MediumHash,
        Volume->Partition,
        (UINT32) Volume->Drive,
        (UINT32) mVolumes[Other].Drive,
        Volume->ContentHash,
        Volume->PathFingerprint,
        Volume->MediaId,
        Volume->Label,
        Volume->Bytes
        );
      continue;
    }

    LogLine (
      "SSE42HV-BOOTMENU: volume %d label=%s bytes=%d mediaid=%d part=%d "
      "int13=%d drv=%d edd=0x%lx ch=0x%lx pathfp=0x%lx",
      (UINT32) mVolumeCount,
      Volume->Label,
      Volume->Bytes,
      Volume->MediaId,
      Volume->Partition,
      Volume->Int13 ? 1 : 0,
      (UINT32) Volume->Drive,
      Volume->MediumHash,
      Volume->ContentHash,
      Volume->PathFingerprint
      );
    mVolumeCount++;
    mProgressVolumes = mVolumeCount;
  }

  mDiagMedia.OpenedCount = mVolumeCount;

  LogLine (
    "SSE42HV-BOOTMENU: VOLDIAG volumes opened=%d rejected=%d duplicates=%d dead-int13=%d reads=%d bytes=%d",
    (UINT32) mDiagMedia.OpenedCount,
    (UINT32) mDiagMedia.SfsRejected,
    (UINT32) mVolumeDuplicates,
    (UINT32) mVolumeSkippedDead,
    mBlockReads,
    mBlockReadBytes
    );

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

//
// A deep rescan is ONE bounded pass: at most this many handles are examined
// and at most this many volumes are re-mounted.  The operator pressed a key;
// a firmware whose driver keeps producing handles must not turn that into a
// hang, and this menu is a volume browser, not a device manager - one pass is
// the contract, not a loop until the handle database stops growing.
//
#define MENU_RESCAN_MAX_HANDLES  512

/**
  The first half of a deep rescan: let driver binding run again on every
  handle, which is exactly what BDS does as "connect all".

  This is the ONLY half that can discover a NEW device.  A device that was
  attached after the firmware's last enumeration (a stick plugged into a port
  the firmware never bound) only becomes visible if a driver binding binds it,
  and that is what this call asks every driver to do.  It cannot help with a
  device that is already bound and whose CONTENTS changed: for that the FAT
  volume has to be torn down, which the second half does.

  Status handling, because "nothing to do" and "failed" are different answers:

    * EFI_SUCCESS          a driver bound (or re-bound) this handle;
    * EFI_ALREADY_STARTED  a driver is already managing it - normal, the
                           common answer for every handle that was already
                           driven at boot;
    * EFI_NOT_FOUND        no driver claims this handle - normal, e.g. the
                           console or a protocol-only handle;
    * anything else        reported (first one named) and counted, never
                           swallowed.  The rescan continues: one bad handle
                           must not stop the other volumes from being
                           re-mounted.
**/
STATIC
VOID
ConnectAllDrivers (
  VOID
  )
{
  EFI_HANDLE  *Handles;
  UINTN       Count;
  UINTN       Limit;
  UINTN       Index;
  UINTN       Bound;
  UINTN       Already;
  UINTN       NoDriver;
  UINTN       Failed;
  UINTN       FirstFailedHandle;
  EFI_STATUS  FirstFailedStatus;

  Handles           = NULL;
  Count             = 0;
  Bound             = 0;
  Already           = 0;
  NoDriver          = 0;
  Failed            = 0;
  FirstFailedHandle = 0;
  FirstFailedStatus = EFI_SUCCESS;

  if (EFI_ERROR (gBS->LocateHandleBuffer (AllHandles, NULL, NULL, &Count, &Handles))) {
    LogLine (
      "SSE42HV-BOOTMENU: rescan connect-all unavailable - the handle database could not be listed"
      );
    return;
  }

  Limit = (Count < MENU_RESCAN_MAX_HANDLES) ? Count : MENU_RESCAN_MAX_HANDLES;

  for (Index = 0; Index < Limit; Index++) {
    EFI_STATUS  Status;

    Status = gBS->ConnectController (Handles[Index], NULL, NULL, TRUE);
    if (!EFI_ERROR (Status)) {
      Bound++;
    } else if (Status == EFI_ALREADY_STARTED) {
      Already++;
    } else if (Status == EFI_NOT_FOUND) {
      NoDriver++;
    } else {
      if (Failed == 0) {
        FirstFailedHandle = Index;
        FirstFailedStatus = Status;
      }

      Failed++;
    }
  }

  LogLine (
    "SSE42HV-BOOTMENU: rescan connect-all handles=%d bound=%d already=%d nodriver=%d failed=%d",
    (UINT32)Limit,
    (UINT32)Bound,
    (UINT32)Already,
    (UINT32)NoDriver,
    (UINT32)Failed
    );

  if (Failed != 0) {
    LogLine (
      "SSE42HV-BOOTMENU: rescan connect-all first failure handle=%d status=%r",
      (UINT32)FirstFailedHandle,
      FirstFailedStatus
      );
  }

  if (Count > Limit) {
    LogLine (
      "SSE42HV-BOOTMENU: rescan connect-all stopped at the %d-handle bound (the firmware listed %d)",
      (UINT32)Limit,
      (UINT32)Count
      );
  }

  FreePool (Handles);
}

/**
  The second half of a deep rescan: tear down and re-create the file system on
  every volume, so the FAT driver reads the medium again.

  EnhancedFatDxe caches everything it read when it mounted a volume - the BPB,
  the root directory entries and the cluster chains - and `OpenVolume()` hands
  the same cached volume back for as long as the driver stays bound.  That is
  why re-running `OpenVolumes()` alone re-read the BLOCK device (the label in
  `VolumeInfo()` follows a backing-file swap) but kept serving the OLD root
  directory.  `DisconnectController()` calls the driver's `Stop()`, which frees
  the cached volume; `ConnectController()` then calls `Start()`, which allocates
  a new one and reads the medium from scratch.

  Failure cases are explicit:

    * EFI_ACCESS_DENIED from DisconnectController: the driver refused to stop
      because a file is still open on that volume.  The volume is left exactly
      as it was, counted as `refused` and named in the log; the rescan still
      finishes the other volumes.  This menu opens files only in FileExists(),
      IsSelf(), LoadSelfIdentity() and the installer, and every one of them
      closes before returning (`EnumerateEntries()` has already called
      `CloseVolumes()` when the key is read), so the shipped path must never
      take this branch - and the probe asserts `refused=0` on every run.
    * DisconnectController returning EFI_NOT_FOUND: nothing was managing the
      handle.  Not an error: ConnectController is still asked to bind a driver,
      which is the point of the pass.
    * any other DisconnectController error, or a ConnectController that does not
      bring the volume back: counted as `failed` and logged with both statuses.
      The volume drops out of the list rather than being reported as fresh.

  The boot volume is NOT exempt.  The menu itself is already loaded in memory,
  so tearing its volume down cannot remove it; what can break is a later
  `LoadImage()` from that volume, which the swap arm proves by booting an entry
  from the volume it just re-mounted.  If the boot volume's driver refuses to
  stop, the refusal is logged and the menu keeps working from the old mount.
**/
STATIC
VOID
RemountVolumes (
  VOID
  )
{
  EFI_HANDLE  *Handles;
  UINTN       Count;
  UINTN       Limit;
  UINTN       Index;
  UINTN       Remounted;
  UINTN       Refused;
  UINTN       Failed;

  Handles   = NULL;
  Count     = 0;
  Remounted = 0;
  Refused   = 0;
  Failed    = 0;

  if (EFI_ERROR (gBS->LocateHandleBuffer (
                        ByProtocol,
                        &gEfiSimpleFileSystemProtocolGuid,
                        NULL,
                        &Count,
                        &Handles
                        )))
  {
    LogLine ("SSE42HV-BOOTMENU: rescan remount skipped - no file system handles");
    return;
  }

  Limit = (Count < MENU_RESCAN_MAX_HANDLES) ? Count : MENU_RESCAN_MAX_HANDLES;

  for (Index = 0; Index < Limit; Index++) {
    EFI_STATUS  DisconnectStatus;
    EFI_STATUS  ConnectStatus;
    CHAR16      Label[24];
    UINT64      Bytes;

    //
    // After [U] the INT13 block path is dead even though its handles (and the
    // file systems bound to them) are still in the database.  Reading one - as
    // the label read below does - goes into a BIOS path whose USB owner is
    // gone: SeaBIOS spins, the board reports the path stops.  The live volume
    // list skips them for the same reason; a rescan must not reintroduce the
    // dead view just because a driver still answers HandleProtocol.
    //
    if (mDiagNativeClaimed && MenuHandleIsInt13 (Handles[Index], NULL)) {
      LogLine (
        "SSE42HV-BOOTMENU: rescan remount %d skipped - Int13 file system whose BIOS path died at [U]",
        (UINT32) Index
        );
      continue;
    }

    //
    // The label is read BEFORE the driver is stopped, from the block device
    // directly, so the log names the volume and shows what the medium says now
    // even when the file system about to be re-read is still the cached one.
    //
    VolumeInfo (Handles[Index], Index, Label, &Bytes);

    DisconnectStatus = gBS->DisconnectController (Handles[Index], NULL, NULL);
    if (DisconnectStatus == EFI_ACCESS_DENIED) {
      Refused++;
      LogLine (
        "SSE42HV-BOOTMENU: rescan remount %d label=%s refused - a file handle is still open (disconnect=%r); volume left as it was",
        (UINT32)Index,
        Label,
        DisconnectStatus
        );
      continue;
    }

    if (EFI_ERROR (DisconnectStatus) && (DisconnectStatus != EFI_NOT_FOUND)) {
      Failed++;
      LogLine (
        "SSE42HV-BOOTMENU: rescan remount %d label=%s failed - disconnect=%r",
        (UINT32)Index,
        Label,
        DisconnectStatus
        );
      continue;
    }

    ConnectStatus = gBS->ConnectController (Handles[Index], NULL, NULL, TRUE);
    if (EFI_ERROR (ConnectStatus)) {
      Failed++;
      LogLine (
        "SSE42HV-BOOTMENU: rescan remount %d label=%s failed - disconnect=%r connect=%r; the volume did not come back",
        (UINT32)Index,
        Label,
        DisconnectStatus,
        ConnectStatus
        );
      continue;
    }

    Remounted++;
    LogLine (
      "SSE42HV-BOOTMENU: rescan remount %d label=%s disconnect=%r connect=%r",
      (UINT32)Index,
      Label,
      DisconnectStatus,
      ConnectStatus
      );
  }

  LogLine (
    "SSE42HV-BOOTMENU: rescan done volumes=%d remounted=%d refused=%d failed=%d",
    (UINT32)Limit,
    (UINT32)Remounted,
    (UINT32)Refused,
    (UINT32)Failed
    );

  FreePool (Handles);
}

/**
  The device/file-system half of a deep rescan, shared by the menu's R/Esc
  handler and the installer screen's R.

  Order matters and is deliberate: connect-all FIRST, because it is what can
  create new block/partition/file-system handles; remount SECOND, so every
  volume that exists after enumeration - the new ones included - is torn down
  and re-read.  Doing it the other way round would re-mount the volumes that
  were already known and then discover new devices with their file systems
  still mounted from the driver's start, i.e. with a cache nobody invalidated.
**/
STATIC
VOID
RescanDevicesAndVolumes (
  VOID
  )
{
  ConnectAllDrivers ();
  RemountVolumes ();
}

/**
  R/Esc on the menu: re-enumerate devices, re-mount the volumes and rebuild the
  entry list.  `EnumerateEntries()` opens each volume, walks the candidate
  table, and closes every volume before it returns, so the next rescan starts
  with no file handle of this application's own open.
**/
STATIC
VOID
DeepRescan (
  VOID
  )
{
  LogLine ("SSE42HV-BOOTMENU: deep rescan begin - connect all, then remount the volumes");
  RescanDevicesAndVolumes ();
  EnumerateEntries ();
  //
  // The bypass check reads the same files the entry list just discovered, so it
  // must run on the fresh list: a medium swapped for one whose loader differs
  // is exactly the state the verdict exists to report.
  //
  ScanForBypass ();
}

#if defined(SSE42HV_BOOTMENU_RESCAN_PROOF)
/**
  Test-only proof of the deep rescan's open-handle case.  Never part of a
  shipped image: the macro is only set by a build that asks for it.

  The rescan tears a volume down with `DisconnectController()`, so a file handle
  this application forgot to close would be torn down under it.  The two
  firmware behaviours are both real:

    * a FAT driver whose `Stop()` refuses while a file is open answers
      `EFI_ACCESS_DENIED`; the rescan must leave that volume alone and say so;
    * the DUET build this menu ships on (edk2-stable201808 EnhancedFatDxe)
      answers `EFI_SUCCESS` and abandons the volume: `FatAbandonVolume()` marks
      every open file `EFI_MEDIA_CHANGED`, so the still-open handle's next
      `Read()` fails instead of silently using the old cache.

  Both are measured here on the volume this menu was booted from:

    1. open the menu's own file and keep it open;
    2. disconnect the volume and record the answer; if the driver agreed,
       prove the leaked handle is dead by reading through it;
    3. close every handle;
    4. disconnect + connect again - must succeed - and re-open the file through
       the fresh mount, which must read the bytes back.

  The point is not the marker: it is that step 4 can only pass when the menu
  holds no file handle of its own at rescan time, which is what the shipped
  path guarantees (EnumerateEntries() closes every volume before the key loop;
  the installer closes every file before returning to its screen).
**/
STATIC
VOID
RescanProof (
  VOID
  )
{
  EFI_HANDLE                       *Handles;
  UINTN                            Count;
  UINTN                            Index;
  EFI_HANDLE                       Volume;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *SimpleFs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_FILE_PROTOCOL                *File;
  EFI_STATUS                       Status;
  EFI_STATUS                       DisconnectStatus;
  EFI_STATUS                       ConnectStatus;
  CHAR16                           *Text;
  UINTN                            ReadSize;
  UINT8                            Head[512];
  BOOLEAN                          Passed;

  Handles          = NULL;
  Count            = 0;
  Volume           = NULL;
  SimpleFs         = NULL;
  Root             = NULL;
  File             = NULL;
  Text             = NULL;
  Passed           = FALSE;
  DisconnectStatus = EFI_SUCCESS;
  ConnectStatus    = EFI_SUCCESS;

  LogLine ("SSE42HV-BOOTMENU: rescan-proof begin");

  if ((mSelfImage == NULL) || (mSelfImage->DeviceHandle == NULL) || (mSelfImage->FilePath == NULL)) {
    LogLine ("SSE42HV-BOOTMENU: rescan-proof FAILED - no loaded-image volume or path");
    goto Done;
  }

  Text = ConvertDevicePathToText (mSelfImage->FilePath, FALSE, FALSE);
  if (Text == NULL) {
    LogLine ("SSE42HV-BOOTMENU: rescan-proof FAILED - the loaded-image path did not convert");
    goto Done;
  }

  if (EFI_ERROR (gBS->LocateHandleBuffer (
                        ByProtocol,
                        &gEfiSimpleFileSystemProtocolGuid,
                        NULL,
                        &Count,
                        &Handles
                        )))
  {
    LogLine ("SSE42HV-BOOTMENU: rescan-proof FAILED - no file system handles");
    goto Done;
  }

  for (Index = 0; Index < Count; Index++) {
    if (Handles[Index] == mSelfImage->DeviceHandle) {
      Volume = Handles[Index];
      break;
    }
  }

  FreePool (Handles);
  Handles = NULL;

  if (Volume == NULL) {
    LogLine ("SSE42HV-BOOTMENU: rescan-proof FAILED - the boot volume is not in the handle database");
    goto Done;
  }

  if (EFI_ERROR (gBS->HandleProtocol (Volume, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&SimpleFs)) ||
      (SimpleFs == NULL) ||
      EFI_ERROR (SimpleFs->OpenVolume (SimpleFs, &Root)) ||
      (Root == NULL))
  {
    LogLine ("SSE42HV-BOOTMENU: rescan-proof FAILED - cannot open the boot volume");
    goto Done;
  }

  Status = Root->Open (Root, &File, Text, EFI_FILE_MODE_READ, 0);
  LogLine ("SSE42HV-BOOTMENU: rescan-proof open=%r file=%s", Status, Text);
  if (EFI_ERROR (Status) || (File == NULL)) {
    LogLine ("SSE42HV-BOOTMENU: rescan-proof FAILED - cannot open the menu's own file");
    goto Done;
  }

  //
  // 1. Ask the volume to stop with the file still open.  Record the answer.
  //
  DisconnectStatus = gBS->DisconnectController (Volume, NULL, NULL);
  LogLine ("SSE42HV-BOOTMENU: rescan-proof with-open-handle disconnect=%r", DisconnectStatus);

  if (DisconnectStatus == EFI_ACCESS_DENIED) {
    //
    // This firmware refuses to stop a volume in use - the clean answer.  The
    // next disconnect, once every handle below is closed, must be accepted.
    //
    LogLine ("SSE42HV-BOOTMENU: rescan-proof refused-with-open-handle - the driver saw the open file");
  } else if (!EFI_ERROR (DisconnectStatus)) {
    //
    // This firmware tore the volume down anyway.  Prove the leaked handle is
    // dead: a read through it must now fail (EnhancedFatDxe marks every open
    // file EFI_MEDIA_CHANGED in FatAbandonVolume()).
    //
    ReadSize = sizeof (Head);
    Status   = File->Read (File, &ReadSize, Head);
    LogLine (
      "SSE42HV-BOOTMENU: rescan-proof leaked-read=%r (the open handle was invalidated by the remount)",
      Status
      );
    if (!EFI_ERROR (Status)) {
      LogLine ("SSE42HV-BOOTMENU: rescan-proof FAILED - an open handle survived the remount");
      goto Done;
    }
  } else {
    LogLine ("SSE42HV-BOOTMENU: rescan-proof FAILED - unexpected disconnect status");
    goto Done;
  }

  //
  // 2. Close every handle this proof holds, then ask again.  Now no handle of
  //    ours can pin the volume: a still-mounted volume answers EFI_SUCCESS, the
  //    already-abandoned case has nothing left to stop (EFI_NOT_FOUND) - both
  //    mean the same thing here - and ConnectController must bring it back.
  //
  if (File != NULL) {
    File->Close (File);
    File = NULL;
  }

  if (Root != NULL) {
    Root->Close (Root);
    Root = NULL;
  }

  DisconnectStatus = gBS->DisconnectController (Volume, NULL, NULL);
  ConnectStatus    = gBS->ConnectController (Volume, NULL, NULL, TRUE);
  LogLine (
    "SSE42HV-BOOTMENU: rescan-proof closed disconnect=%r connect=%r",
    DisconnectStatus,
    ConnectStatus
    );

  SimpleFs = NULL;
  if (((DisconnectStatus != EFI_SUCCESS) && (DisconnectStatus != EFI_NOT_FOUND)) ||
      EFI_ERROR (ConnectStatus) ||
      EFI_ERROR (gBS->HandleProtocol (Volume, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&SimpleFs)) ||
      (SimpleFs == NULL) ||
      EFI_ERROR (SimpleFs->OpenVolume (SimpleFs, &Root)) ||
      (Root == NULL))
  {
    LogLine ("SSE42HV-BOOTMENU: rescan-proof FAILED - the closed volume did not come back");
    goto Done;
  }

  Status = Root->Open (Root, &File, Text, EFI_FILE_MODE_READ, 0);
  if (!EFI_ERROR (Status) && (File != NULL)) {
    ReadSize = sizeof (Head);
    Status   = File->Read (File, &ReadSize, Head);
    LogLine ("SSE42HV-BOOTMENU: rescan-proof reopened read=%r bytes=%d", Status, (UINT32)ReadSize);
    Passed = !EFI_ERROR (Status) && (ReadSize != 0);
  } else {
    LogLine ("SSE42HV-BOOTMENU: rescan-proof reopened read=open %r", Status);
  }

Done:
  if (File != NULL) {
    File->Close (File);
  }

  if (Root != NULL) {
    Root->Close (Root);
  }

  if (Text != NULL) {
    FreePool (Text);
  }

  if (Passed) {
    LogLine ("SSE42HV-BOOTMENU: rescan-proof PASS");
  } else {
    LogLine ("SSE42HV-BOOTMENU: rescan-proof FAILED");
  }

  LogLine ("SSE42HV-BOOTMENU: rescan-proof done");
  CpuDeadLoop ();
}
#endif

/**
  Is this candidate this very application?  Booting ourselves from the menu
  would nest a second copy of the menu, whose own timeout would boot the next
  entry - an unpredictable recursion instead of a boot manager.

  Two tests, because one is not enough:

   1. same volume handle and same path - the common case;
   2. same file size and same first 512 bytes, but ONLY on the same medium:
      DUET's CSM block I/O can expose one stick twice (measured: hd0p1 and
      hd1p1 in the ATA rig), and a handle comparison alone misses the second
      view of that medium.

  The second test deliberately requires the (device path, MediaId) identity of
  the loaded image's medium.  Without it, a second stick flashed with the SAME
  release image is byte-identical to this menu and was skipped as "self" - the
  board's "the second stick is never offered".  Two media are two boot targets
  even when their bytes are identical; only a second view of the SAME medium is
  self.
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

  //
  // Different medium: a byte-identical loader there is a bootable target, not
  // this application.  This is the whole point of the identity rule for self.
  //
  if ((mSelfPathFingerprint == 0) ||
      (Volume->PathFingerprint != mSelfPathFingerprint) ||
      (Volume->MediaId != mSelfMediaId))
  {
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
  mSelfPathFingerprint = 0;
  mSelfMediaId  = 0;
  Handles       = NULL;
  Count         = 0;

  if ((mSelfImage == NULL) || (mSelfImage->FilePath == NULL) || (mSelfImage->DeviceHandle == NULL)) {
    return;
  }

  //
  // Record the medium identity of the volume this application was loaded
  // from, in the same shape MENU_VOLUME uses.  IsSelf() compares it before it
  // is allowed to skip a byte-identical loader, so a second stick flashed with
  // this same image is not mistaken for a second view of the boot medium.
  //
  {
    EFI_BLOCK_IO_PROTOCOL     *SelfBlockIo;
    EFI_DEVICE_PATH_PROTOCOL  *SelfNode;
    UINTN                     SelfPathSize;

    SelfBlockIo = NULL;
    SelfNode    = DevicePathFromHandle (mSelfImage->DeviceHandle);
    if (SelfNode != NULL) {
      SelfPathSize = GetDevicePathSize (SelfNode);
      if (SelfPathSize != 0) {
        mSelfPathFingerprint = MenuHash (SelfNode, SelfPathSize, 0);
      }
    }

    if (!EFI_ERROR (gBS->HandleProtocol (mSelfImage->DeviceHandle, &gEfiBlockIoProtocolGuid, (VOID **)&SelfBlockIo)) &&
        (SelfBlockIo != NULL) && (SelfBlockIo->Media != NULL))
    {
      mSelfMediaId = SelfBlockIo->Media->MediaId;
    }

    LogLine (
      "SSE42HV-BOOTMENU: self medium pathfp=0x%lx mediaid=%d - a byte-identical loader on another medium is NOT self",
      mSelfPathFingerprint,
      mSelfMediaId
      );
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

  The list is built LIVE: OpenVolumes() walks the SimpleFileSystem handles that
  exist at this instant, and the only input from the past is the diagnostic
  record, which is NOT consulted here.  After [U] the INT13 file systems are
  skipped inside OpenVolumes() because their block path is dead, so the list can
  never mix the two mutually exclusive views.

  Every stage is timed and counted.  The board spends more than a minute in this
  application; the log has to say which stage owns it.
**/
STATIC
VOID
EnumerateEntries (
  VOID
  )
{
  UINTN   Candidate;
  UINTN   Volume;
  UINTN   VolumeCount;
  UINT64  StartMs;
  UINT64  OpenMs;
  UINT64  ProbeMs;
  UINT64  DiagMs;
  UINT64  ReadsBefore;

  mEntryCount   = 0;
  mSelected     = 0;
  mFirstVisible = 0;
  //
  // A rescan can change the labels and sizes the columns were measured from,
  // so the next painted page logs its own geometry.
  //
  mGfxTableLogged = FALSE;
  mEnumerating    = TRUE;
  mProgressVolumes = 0;
  mProgressEntries = 0;
  ReadsBefore     = mBlockReads;
  StartMs         = MenuClockMs ();

  //
  // Paint the WORKING state before the first read.  The board used to show a
  // finished-looking menu with no selectable items for the whole enumeration
  // and then time it out; a page that says what it is doing cannot be mistaken
  // for an empty result.
  //
  PaintProgress ("scanning media", 0, 0);

#if defined(SSE42HV_BOOTMENU_SLOW_ENUM_MS)
  //
  // TEST BUILD ONLY: stretch the first enumeration so a Bochs capture can see
  // the page the board showed for ~20 s.  It is the same code path the board
  // takes; only the duration is made deterministic.  Never defined in a
  // shipped build.
  //
  gBS->Stall ((UINTN) SSE42HV_BOOTMENU_SLOW_ENUM_MS * 1000);
  PaintProgress ("scanning media (test build: enumeration held)", 0, 0);
#endif

  OpenVolumes ();
  OpenMs = MenuElapsedMs (StartMs);
  mProgressVolumes = mVolumeCount;
  PaintProgress ("scanning media", mVolumeCount, 0);

  if (mVolumeCount == 0) {
    UINT64  EmptyDiagStart;

    CloseVolumes ();
    //
    // v60: even with no volume to walk, name what the firmware did publish -
    // this is the log the empty-list diagnosis is made from, and it must exist
    // on the no-media path as well as on the normal one.
    //
    EmptyDiagStart = MenuClockMs ();
    DiagGatherMedia ();
    DiagMs = MenuElapsedMs (EmptyDiagStart);
    mEnumerating = FALSE;
    LogLine (
      "SSE42HV-BOOTMENU: time enumerate total=%dms open=%dms probe=0ms diag=%dms "
      "volumes=0 entries=0 reads=%d dup=%d dead=%d",
      MenuElapsedMs (StartMs),
      (UINT32) OpenMs,
      (UINT32) DiagMs,
      (UINT32)(mBlockReads - ReadsBefore),
      (UINT32) mVolumeDuplicates,
      (UINT32) mVolumeSkippedDead
      );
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
      mProgressEntries = mEntryCount;
    }
  }

  ProbeMs = MenuElapsedMs (StartMs + OpenMs);
  //
  // CloseVolumes() zeroes mVolumeCount; the timing line still has to name how
  // many volumes the live walk found, or it reports 0 on every boot.
  //
  VolumeCount = mVolumeCount;

  CloseVolumes ();

  //
  // The media half of the diagnosis is a BLOCK-DEVICE sweep: sector 0, every
  // partition's VBR, every FAT directory of every block handle.  It is worth
  // its cost on [D] and on the no-media path (it is what names the failure),
  // and it is worth nothing on a menu that already has entries - the status row
  // and the table never read it there.  Deferring it is a pure win: it used to
  // run on every boot, every [R] and every [U].
  //
  DiagMs = 0;
  if (mEntryCount == 0) {
    UINT64  DiagStart;

    DiagStart = MenuClockMs ();
    DiagGatherMedia ();
    DiagMs = MenuElapsedMs (DiagStart);
  } else {
    LogLine (
      "SSE42HV-BOOTMENU: diag media gather deferred to [D] (entries=%d) - "
      "the block sweep is not on the boot path",
      (UINT32) mEntryCount
      );
  }

  mEnumerating = FALSE;
  LogLine (
    "SSE42HV-BOOTMENU: time enumerate total=%dms open=%dms probe=%dms diag=%dms "
    "volumes=%d entries=%d reads=%d dup=%d dead=%d",
    MenuElapsedMs (StartMs),
    (UINT32) OpenMs,
    (UINT32) ProbeMs,
    (UINT32) DiagMs,
    (UINT32) VolumeCount,
    (UINT32) mEntryCount,
    (UINT32)(mBlockReads - ReadsBefore),
    (UINT32) mVolumeDuplicates,
    (UINT32) mVolumeSkippedDead
    );
}

/**
  Which entry should the timeout boot?  The configured default when it is
  usable and not bypassed, otherwise the next entry that is not bypassed.
  Returns MENU_MAX_ENTRIES when every entry is bypassed - the caller then keeps
  the menu open instead of booting a chain it just told the user is broken.
**/
STATIC
UINTN
AutoBootEntry (
  VOID
  )
{
  UINTN  Start;
  UINTN  Offset;
  UINTN  Index;

  if (mEntryCount == 0) {
    return MENU_MAX_ENTRIES;
  }

  Start = ((mConfigDefaultIndex >= 1) && (mConfigDefaultIndex <= mEntryCount))
          ? (mConfigDefaultIndex - 1)
          : 0;

  for (Offset = 0; Offset < mEntryCount; Offset++) {
    Index = (Start + Offset) % mEntryCount;
    if (!mEntryBypassed[Index]) {
      return Index;
    }
  }

  return MENU_MAX_ENTRIES;
}

/**
  Look for the user's scenario: this project's other ESP files are present, but
  `\EFI\BOOT\BOOTX64.EFI` is not the file this menu is running from.

  Two places are checked, and they answer different questions:

    * the volume this menu booted from - if that volume's generic loader path is
      not the running image (the menu was loaded from another path on the same
      disk), then booting that disk normally starts something else, so no
      hypervisor;
    * every enumerated `\EFI\BOOT\BOOTX64.EFI` entry on another volume - the
      installed disk whose loader a Windows feature update replaced.  This is
      the case the user described, and the menu must not auto-boot it.

  Read-only: the install library's size+digest comparison does the work, using
  the running application's own file as the reference (the same reference
  install/repair copies from).  Logged once per boot, and once more for the
  verdict itself, so a serial capture is the evidence.
**/
STATIC
VOID
ScanForBypass (
  VOID
  )
{
  EFI_HANDLE  Self;
  CHAR16      *SelfPath;
  CHAR8       Detail[96];
  UINTN       Index;
  UINTN       Auto;

  Self           = (mSelfImage != NULL) ? mSelfImage->DeviceHandle : NULL;
  SelfPath       = NULL;
  mBypassCount   = 0;
  mSelfBypassed  = FALSE;
  mBypassDetail[0] = '\0';
  mBypassVolume[0] = L'\0';

  for (Index = 0; Index < MENU_MAX_ENTRIES; Index++) {
    mEntryBypassed[Index] = FALSE;
  }

  if ((Self == NULL) || (mSelfImage == NULL) || (mSelfImage->FilePath == NULL)) {
    LogLine ("SSE42HV-BOOTMENU: bypass check skipped - the running volume is unknown");
    return;
  }

  SelfPath = ConvertDevicePathToText (mSelfImage->FilePath, FALSE, FALSE);
  if (SelfPath == NULL) {
    LogLine ("SSE42HV-BOOTMENU: bypass check skipped - the running path did not convert");
    return;
  }

  if (InstallVolumeChainBypassed (Self, Self, SelfPath, Detail, sizeof (Detail))) {
    mSelfBypassed = TRUE;
    mBypassCount++;
    AsciiSPrint (mBypassDetail, sizeof (mBypassDetail), "%a", Detail);
    UnicodeSPrint (mBypassVolume, sizeof (mBypassVolume), L"%s", mSelfVolumeLabel);
    LogLine (
      "SSE42HV-BOOTMENU: HYPERVISOR BYPASSED on the volume this menu booted from: %a "
      "(the menu was loaded from %s, not from \\EFI\\BOOT\\BOOTX64.EFI)",
      Detail,
      SelfPath
      );
  }

  for (Index = 0; Index < mEntryCount; Index++) {
    if (!PathEquals (mEntries[Index].Path, L"\\EFI\\BOOT\\BOOTX64.EFI")) {
      continue;
    }

    if (mEntries[Index].Handle == Self) {
      continue;                       // that volume was checked above
    }

    if (InstallVolumeChainBypassed (
          mEntries[Index].Handle,
          Self,
          SelfPath,
          Detail,
          sizeof (Detail)
          ))
    {
      mEntryBypassed[Index] = TRUE;
      mBypassCount++;
      if ((mBypassDetail[0] == '\0') || mSelfBypassed) {
        AsciiSPrint (mBypassDetail, sizeof (mBypassDetail), "%a", Detail);
        CopyMem (mBypassVolume, mEntries[Index].Volume, sizeof (mBypassVolume));
      }

      LogLine (
        "SSE42HV-BOOTMENU: HYPERVISOR BYPASSED: entry %d volume=%s path=%s - %a",
        (UINT32)(Index + 1),
        mEntries[Index].Volume,
        mEntries[Index].Path,
        Detail
        );
    }
  }

  if (mBypassCount != 0) {
    LogLine (
      "SSE42HV-BOOTMENU: HYPERVISOR BYPASSED: \\EFI\\BOOT\\BOOTX64.EFI was replaced "
      "(size/digest mismatch) - this disk will boot without the hypervisor; "
      "[A] then [I] repairs it"
      );
    LogLine (
      "SSE42HV-BOOTMENU: bypass check: %d bypassed chain(s), first volume %s; "
      "the timeout will not boot one",
      (UINT32)mBypassCount,
      mBypassVolume
      );

    //
    // The countdown must not start on a bypassed entry.  Keep the configured
    // default selected when it is usable; otherwise move the selection to the
    // first chain that is not bypassed, and say so.
    //
    Auto = AutoBootEntry ();
    if (Auto == MENU_MAX_ENTRIES) {
      LogLine ("SSE42HV-BOOTMENU: bypass check: every entry is bypassed - the timeout is disabled");
    } else if (Auto != mSelected) {
      LogLine (
        "SSE42HV-BOOTMENU: bypass check: the timeout will boot entry %d instead of %d",
        (UINT32)(Auto + 1),
        (UINT32)(mSelected + 1)
        );
      mSelected = Auto;
    }
  } else {
    LogLine ("SSE42HV-BOOTMENU: bypass check: every \\EFI\\BOOT\\BOOTX64.EFI matches this menu");
  }

  FreePool (SelfPath);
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

//
// ---------------------------------------------------------------------------
// READ-ONLY DIAGNOSTICS: the facts behind the two verdicts.
// ---------------------------------------------------------------------------
//

//
// The CPUID.1:ECX bits that decide whether this driver can run, and the ones a
// guest will see.  Names are short because the whole decoded set has to fit on
// one 79-column row.
//
STATIC CONST MENU_DIAG_BIT  mDiagEcxBits[] = {
  {  0, "SSE3"        },
  {  1, "PCLMULQDQ"   },
  {  5, "VMX"         },
  {  9, "SSSE3"       },
  { 12, "FMA"         },
  { 13, "CMPXCHG16B"  },
  { 19, "SSE4.1"      },
  { 20, "SSE4.2"      },
  { 21, "x2APIC"      },
  { 22, "MOVBE"       },
  { 23, "POPCNT"      },
  { 25, "AES-NI"      },
  { 26, "XSAVE"       },
  { 27, "OSXSAVE"     },
  { 28, "AVX"         },
  { 29, "F16C"        },
  { 30, "RDRAND"      },
  { 31, "HYPERVISOR"  }
};

STATIC CONST MENU_DIAG_BIT  mDiagEdxBits[] = {
  {  0, "FPU"   },
  {  4, "TSC"   },
  {  5, "MSR"   },
  {  6, "PAE"   },
  {  8, "CX8"   },
  {  9, "APIC"  },
  { 11, "SEP"   },
  { 13, "PGE"   },
  { 15, "CMOV"  },
  { 23, "MMX"   },
  { 24, "FXSR"  },
  { 25, "SSE"   },
  { 26, "SSE2"  },
  { 28, "HTT"   }
};

//
// The subset the detail page prints on its 79-column rows: the bits the driver
// gates on and the bits the emulator's guest policy touches.  The full decoded
// set is on COM1 (`diag cpuid1`), where the line has no width limit.
//
STATIC CONST MENU_DIAG_BIT  mDiagEcxKeyBits[] = {
  {  5, "VMX"         },
  { 19, "SSE4.1"      },
  { 20, "SSE4.2"      },
  { 21, "x2APIC"      },
  { 23, "POPCNT"      },
  { 26, "XSAVE"       },
  { 27, "OSXSAVE"     },
  { 31, "HYPERVISOR"  }
};

STATIC CONST MENU_DIAG_BIT  mDiagEdxKeyBits[] = {
  {  9, "APIC"  },
  { 25, "SSE"   },
  { 26, "SSE2"  },
  { 28, "HTT"   }
};

/**
  Read a little-endian integer out of a sector, explicitly: the scanner parses
  on-disk structures, and a packed C struct would make the compiler's alignment
  rules part of the on-disk format.
**/
STATIC
UINT16
DiagLe16 (
  IN CONST UINT8  *Data
  )
{
  return (UINT16)((UINT16)Data[0] | ((UINT16)Data[1] << 8));
}

STATIC
UINT32
DiagLe32 (
  IN CONST UINT8  *Data
  )
{
  return (UINT32)Data[0] |
         ((UINT32)Data[1] << 8) |
         ((UINT32)Data[2] << 16) |
         ((UINT32)Data[3] << 24);
}

STATIC
UINT64
DiagLe64 (
  IN CONST UINT8  *Data
  )
{
  return (UINT64)DiagLe32 (Data) | ((UINT64)DiagLe32 (Data + 4) << 32);
}

/**
  Render the set bits of Value as space-separated names, bounded by OutSize.
  An empty string means no known bit is set.

  MENU_DIAG_BIT.Bit is the bit NUMBER (5 for VMX, 31 for HYPERVISOR), not a
  mask.  This function used to test `Value & Bits[Index].Bit`, i.e. it used the
  number as a mask: bit 5's mask is 0x20, but `Value & 5` is nonzero for almost
  any word, so nearly every entry "matched" and the page printed the whole
  vocabulary - `VMX SSE4.1 SSE4.2 x2APIC POPCNT XSAVE OSXSAVE HYPERVISOR` - for
  the host's 0x0408E3BD, whose real decode is `VMX SSE4.1 XSAVE`.  That made a
  policy-looking list sit next to a hex word that did not contain those bits,
  and the resulting "x2APIC is advertised" reading was investigated as a hang
  cause.  Shift the number; do not reintroduce the mask confusion.
**/
STATIC
VOID
DiagFormatBits (
  IN  UINT32               Value,
  IN  CONST MENU_DIAG_BIT  *Bits,
  IN  UINTN                Count,
  OUT CHAR8                *Out,
  IN  UINTN                OutSize
  )
{
  UINTN  Index;
  UINTN  Used;
  UINTN  Length;

  if ((Out == NULL) || (OutSize == 0)) {
    return;
  }

  Out[0] = '\0';
  Used   = 0;

  for (Index = 0; Index < Count; Index++) {
    if ((Value & ((UINT32)1u << Bits[Index].Bit)) == 0) {
      continue;
    }

    Length = AsciiStrLen (Bits[Index].Name);
    if ((Used + Length + 2) >= OutSize) {
      break;
    }

    if (Used != 0) {
      Out[Used++] = ' ';
    }

    CopyMem (&Out[Used], Bits[Index].Name, Length);
    Used           += Length;
    Out[Used]       = '\0';
  }
}

/**
  Case-insensitive compare of an on-disk 8.3 name (11 bytes, not NUL
  terminated) with a NUL-terminated literal of exactly 11 characters.
**/
STATIC
BOOLEAN
DiagNameEquals (
  IN CONST UINT8  *Entry,
  IN CONST CHAR8  *Name11
  )
{
  UINTN  Index;
  CHAR8  A;
  CHAR8  B;

  for (Index = 0; Index < 11; Index++) {
    A = (CHAR8)Entry[Index];
    B = Name11[Index];

    if ((A >= 'a') && (A <= 'z')) {
      A = (CHAR8)(A - 'a' + 'A');
    }

    if ((B >= 'a') && (B <= 'z')) {
      B = (CHAR8)(B - 'a' + 'A');
    }

    if (A != B) {
      return FALSE;
    }
  }

  return TRUE;
}

/**
  Read Count blocks at Lba into the diagnostics buffer and return the device's
  own EFI_STATUS alongside the BOOLEAN.  The status is what separates
  MediaPresent=FALSE (EFI_NO_MEDIA) from a transport error
  (EFI_DEVICE_ERROR/EFI_TIMEOUT) in the media page's `read:` line.
**/
STATIC
BOOLEAN
DiagReadBlocksStatus (
  IN  EFI_BLOCK_IO_PROTOCOL  *Bio,
  IN  UINT64                 Lba,
  IN  UINTN                  Count,
  OUT EFI_STATUS             *Status
  )
{
  UINT32  BlockSize;
  UINTN   Bytes;

  *Status = EFI_INVALID_PARAMETER;

  if ((Bio == NULL) || (Bio->Media == NULL)) {
    return FALSE;
  }

  BlockSize = Bio->Media->BlockSize;
  if ((BlockSize == 0) || (BlockSize > sizeof (mDiagSector)) || (Count == 0)) {
    return FALSE;
  }

  Bytes = Count * BlockSize;
  if (Bytes > sizeof (mDiagSector)) {
    return FALSE;
  }

  ZeroMem (mDiagSector, Bytes);

  mBlockReads++;
  mBlockReadBytes += Bytes;
  *Status = Bio->ReadBlocks (Bio, Bio->Media->MediaId, Lba, Bytes, mDiagSector);
  return (BOOLEAN)!EFI_ERROR (*Status);
}

/**
  Read Count blocks at Lba into the diagnostics buffer.  Read-only, bounded by
  the buffer and by the device's own block size, so the same code runs on 512 B
  and 4 KiB media.
**/
STATIC
BOOLEAN
DiagReadBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *Bio,
  IN UINT64                 Lba,
  IN UINTN                  Count
  )
{
  EFI_STATUS  Status;

  return DiagReadBlocksStatus (Bio, Lba, Count, &Status);
}

/**
  Parse and validate a FAT boot sector.  Every field a directory read depends
  on is checked here, so an arbitrary sector cannot become an out-of-range LBA;
  an invalid sector is reported by name, never guessed at.
**/
STATIC
VOID
DiagFatParse (
  IN  EFI_BLOCK_IO_PROTOCOL  *Bio,
  IN  UINT64                 BaseLba,
  IN  CONST UINT8            *Vbr,
  OUT MENU_DIAG_FAT          *Fat
  )
{
  UINT32  FatSize32;
  UINT32  RootEntries;
  UINT32  TotalSectors16;
  UINTN   Cell;

  ZeroMem (Fat, sizeof (*Fat));
  Fat->Bio     = Bio;
  Fat->BaseLba = BaseLba;

  Fat->BytesPerSector    = DiagLe16 (Vbr + 11);
  Fat->SectorsPerCluster = Vbr[13];
  Fat->ReservedSectors   = DiagLe16 (Vbr + 14);
  Fat->NumFats           = Vbr[16];
  RootEntries            = DiagLe16 (Vbr + 17);
  TotalSectors16         = DiagLe16 (Vbr + 19);
  FatSize32              = DiagLe32 (Vbr + 36);
  Fat->TotalSectors      = DiagLe32 (Vbr + 32);
  if (Fat->TotalSectors == 0) {
    Fat->TotalSectors = TotalSectors16;
  }

  if ((CompareMem (Vbr + 82, "FAT32   ", 8) == 0) && (FatSize32 != 0)) {
    Fat->Fat32       = TRUE;
    Fat->SectorsPerFat = FatSize32;
    Fat->RootCluster = DiagLe32 (Vbr + 44) & 0x0FFFFFFFu;
  } else if ((CompareMem (Vbr + 54, "FAT16   ", 8) == 0) ||
             (CompareMem (Vbr + 54, "FAT12   ", 8) == 0))
  {
    Fat->Fat16         = TRUE;
    Fat->SectorsPerFat = DiagLe16 (Vbr + 22);
  } else {
    AsciiSPrint (Fat->Invalid, sizeof (Fat->Invalid), "no FAT signature");
    return;
  }

  //
  // BPB sanity.  Each failure is a named answer, because "the volume is not
  // FAT" and "the volume is FAT but its BPB is impossible" are different facts.
  //
  if ((Fat->BytesPerSector < 512) || (Fat->BytesPerSector > 4096) ||
      ((Fat->BytesPerSector & (Fat->BytesPerSector - 1)) != 0))
  {
    AsciiSPrint (Fat->Invalid, sizeof (Fat->Invalid), "bytes/sector=%d", Fat->BytesPerSector);
    return;
  }

  if ((Fat->SectorsPerCluster == 0) || (Fat->SectorsPerCluster > 128) ||
      ((Fat->SectorsPerCluster & (Fat->SectorsPerCluster - 1)) != 0))
  {
    AsciiSPrint (Fat->Invalid, sizeof (Fat->Invalid), "sectors/cluster=%d", Fat->SectorsPerCluster);
    return;
  }

  if ((Fat->BytesPerSector * Fat->SectorsPerCluster) > 65536) {
    AsciiSPrint (Fat->Invalid, sizeof (Fat->Invalid), "cluster=%d B", Fat->BytesPerSector * Fat->SectorsPerCluster);
    return;
  }

  if ((Fat->NumFats == 0) || (Fat->NumFats > 2) || (Fat->ReservedSectors == 0) ||
      (Fat->SectorsPerFat == 0) || (Fat->TotalSectors == 0))
  {
    AsciiSPrint (Fat->Invalid, sizeof (Fat->Invalid), "BPB fields zero");
    return;
  }

  if (Fat->Fat32 && (Fat->RootCluster < 2)) {
    AsciiSPrint (Fat->Invalid, sizeof (Fat->Invalid), "root cluster=%d", Fat->RootCluster);
    return;
  }

  Fat->DataStart = (UINT64)Fat->ReservedSectors +
                   ((UINT64)Fat->NumFats * (UINT64)Fat->SectorsPerFat);
  if (Fat->DataStart >= Fat->TotalSectors) {
    AsciiSPrint (Fat->Invalid, sizeof (Fat->Invalid), "data start past the volume");
    return;
  }

  Fat->ClusterCount = (Fat->TotalSectors - (UINT32)Fat->DataStart) / Fat->SectorsPerCluster;
  if (Fat->ClusterCount < 1) {
    AsciiSPrint (Fat->Invalid, sizeof (Fat->Invalid), "zero clusters");
    return;
  }

  //
  // The label lives in the boot sector for both FAT16 and FAT32.
  //
  for (Cell = 0; Cell < 11; Cell++) {
    Fat->Label[Cell] = (CHAR8)Vbr[(Fat->Fat32 ? 71 : 43) + Cell];
  }

  Fat->Label[11] = '\0';
  while ((Cell > 0) && (Fat->Label[Cell - 1] == ' ')) {
    Fat->Label[--Cell] = '\0';
  }

  if (Cell == 0) {
    AsciiSPrint (Fat->Label, sizeof (Fat->Label), "NO NAME");
  }

  Fat->Valid = TRUE;
}

/**
  Follow one FAT cluster link.  Bounded by the cluster count the BPB implies,
  so a corrupted chain cannot walk off the volume.
**/
STATIC
BOOLEAN
DiagFatNextCluster (
  IN  MENU_DIAG_FAT  *Fat,
  IN  UINT32         Cluster,
  OUT UINT32         *Next
  )
{
  UINT64  Offset;
  UINT64  Lba;
  UINT32  Entry;

  Offset = (UINT64)Cluster * 4;
  Lba    = Fat->BaseLba + Fat->ReservedSectors + (Offset / Fat->BytesPerSector);
  if (!DiagReadBlocks (Fat->Bio, Lba, 1)) {
    return FALSE;
  }

  Entry = DiagLe32 (&mDiagSector[Offset % Fat->BytesPerSector]) & 0x0FFFFFFFu;
  if ((Entry < 2) || (Entry >= 0x0FFFFFF8u)) {
    return FALSE;
  }

  if (Entry >= (Fat->ClusterCount + 2)) {
    return FALSE;
  }

  *Next = Entry;
  return TRUE;
}

/**
  Look one 8.3 name up in a FAT32 directory, following at most eight clusters
  of the chain.  The ESP's \EFI and \EFI\BOOT directories are one cluster each
  on every real medium; the bound is there so a corrupt chain cannot loop.
**/
STATIC
BOOLEAN
DiagFatDirLookup (
  IN  MENU_DIAG_FAT  *Fat,
  IN  UINT32         DirCluster,
  IN  CONST CHAR8    *Name11,
  OUT UINT32         *FoundCluster,
  OUT UINT32         *FoundBytes,
  OUT UINT8          *FoundAttr
  )
{
  UINT32       Cluster;
  UINT64       Lba;
  UINTN        Hop;
  UINTN        Sector;
  UINTN        Entry;
  CONST UINT8  *Dir;

  Cluster = DirCluster;
  for (Hop = 0; Hop < 8; Hop++) {
    Lba = Fat->BaseLba + Fat->DataStart +
          ((UINT64)(Cluster - 2) * (UINT64)Fat->SectorsPerCluster);

    for (Sector = 0; Sector < Fat->SectorsPerCluster; Sector++) {
      if (!DiagReadBlocks (Fat->Bio, Lba + Sector, 1)) {
        return FALSE;
      }

      for (Entry = 0; Entry < (Fat->BytesPerSector / 32); Entry++) {
        Dir = &mDiagSector[Entry * 32];

        if (Dir[0] == 0x00) {
          return FALSE;                 // end of directory
        }

        if (Dir[0] == 0xE5) {
          continue;                     // deleted
        }

        if (Dir[11] == 0x0F) {
          continue;                     // long file name
        }

        if ((Dir[11] & 0x08) != 0) {
          continue;                     // volume label
        }

        if (!DiagNameEquals (Dir, Name11)) {
          continue;
        }

        *FoundCluster = (UINT32)DiagLe16 (Dir + 26) |
                        ((UINT32)DiagLe16 (Dir + 20) << 16);
        *FoundBytes   = DiagLe32 (Dir + 28);
        *FoundAttr    = Dir[11];
        return TRUE;
      }
    }

    if (!DiagFatNextCluster (Fat, Cluster, &Cluster)) {
      return FALSE;
    }
  }

  return FALSE;
}

/**
  Record one FAT volume the block-device scan found and, for FAT32, answer the
  question the whole fallback exists for: does \EFI\BOOT\BOOTX64.EFI exist on
  it?  Three states are kept separate on purpose - no EFI directory, an EFI
  directory with no loader, and the loader present - because the caller reports
  them differently.
**/
STATIC
VOID
DiagProbeFat (
  IN EFI_BLOCK_IO_PROTOCOL  *Bio,
  IN UINTN                  BlockIndex,
  IN UINT32                 Partition,
  IN BOOLEAN                EspType,
  IN UINT64                 ReadBaseLba,
  IN UINT64                 VolumeStart,
  IN CONST UINT8            *Vbr
  )
{
  MENU_DIAG_FAT  Fat;
  MENU_DIAG_VOL  *Vol;
  MENU_DIAG_VOL  *Existing;
  UINTN          Index;
  BOOLEAN        SameMedium;
  UINT32         Cluster;
  UINT32         Bytes;
  UINT8          Attr;
  UINT32         BootCluster;
  UINT32         BootBytes;
  UINT8          BootAttr;
  UINT32         FileCluster;
  UINT32         FileBytes;
  UINT8          FileAttr;

  DiagFatParse (Bio, ReadBaseLba, Vbr, &Fat);
  if (!Fat.Valid) {
    LogLine (
      "SSE42HV-BOOTMENU: diag volume block=%d part=%d invalid=%a",
      (UINT32)BlockIndex, (UINT32)Partition, Fat.Invalid
      );
    return;
  }

  if (mDiagMedia.Volumes >= MENU_DIAG_VOL_MAX) {
    return;
  }

  Vol = &mDiagMedia.Vol[mDiagMedia.Volumes];
  ZeroMem (Vol, sizeof (*Vol));

  Vol->BlockIndex = BlockIndex;
  Vol->Partition  = Partition;
  Vol->Fat32      = Fat.Fat32;
  Vol->Fat16      = Fat.Fat16;
  Vol->EspType    = EspType;
  Vol->FromPartition = mDiagMedia.Block[BlockIndex].LogicalPartition;
  Vol->BaseLba    = VolumeStart;
  Vol->ParentPathFp = mDiagMedia.Block[BlockIndex].ParentPathFp;
  Vol->MediumHash =
    (mDiagMedia.Block[BlockIndex].Drive != 0xFF)
      ? Int13ProbeMediaHash (mDiagMedia.Block[BlockIndex].Drive)
      : 0;
  CopyMem (Vol->Label, Fat.Label, sizeof (Vol->Label));
  Vol->Bytes = MultU64x64 ((UINT64)Fat.TotalSectors, (UINT64)Fat.BytesPerSector);

  //
  // ONE ROW PER VOLUME.  The [D] scan walks a whole disk's partition table AND
  // the partition handles the firmware published, so the same volume used to
  // be recorded twice (the board's vol0.1 and vol2.1 of a SINGLE stick).  Its
  // two views agree on the absolute start LBA, the byte size, and the medium:
  //
  //   INT13    the BIOS's EDD 3.0 device path (two aliasing drive numbers
  //            answer the same hash);
  //   native   the device path up to the partition node (one disk, and every
  //            partition handle on it, share it).
  //
  // Two genuinely different media never agree on the medium part.  The row is
  // skipped with a log line, never silently.
  //
  for (Index = 0; Index < mDiagMedia.Volumes; Index++) {
    Existing = &mDiagMedia.Vol[Index];
    SameMedium = FALSE;
    if ((Vol->MediumHash != 0) && (Existing->MediumHash == Vol->MediumHash)) {
      SameMedium = TRUE;
    } else if ((Vol->MediumHash == 0) && (Vol->ParentPathFp != 0) &&
               (Existing->ParentPathFp == Vol->ParentPathFp)) {
      SameMedium = TRUE;
    }

    if (SameMedium && (Existing->BaseLba == Vol->BaseLba) &&
        (Existing->Bytes == Vol->Bytes))
    {
      //
      // Prefer the partition-handle view when it is the one being skipped:
      // it is the handle the firmware could have bound a file system to, and
      // the "unbound loader" verdict is decided from exactly that fact.  The
      // Fat32/Fat16/LoaderVolumes counters were incremented for the existing
      // row and are not incremented again.
      //
      if (Vol->FromPartition && !Existing->FromPartition) {
        CopyMem (Existing, Vol, sizeof (*Existing));
        if (Existing->Loader && !mDiagMedia.Block[BlockIndex].HasSfs) {
          mDiagMedia.UnboundLoaders++;
        }
      }

      LogLine (
        "SSE42HV-BOOTMENU: diag volume block=%d part=%d DUPLICATE view of "
        "vol%d.%d (base=%ld bytes=%ld edd=0x%lx pfp=0x%lx) - one row per volume",
        (UINT32)BlockIndex,
        (UINT32)Partition,
        (UINT32)Existing->BlockIndex,
        (UINT32)Existing->Partition,
        Vol->BaseLba,
        Vol->Bytes,
        Vol->MediumHash,
        Vol->ParentPathFp
        );
      return;
    }
  }

  if (Fat.Fat32) {
    mDiagMedia.Fat32++;

    if (Fat.BytesPerSector != Bio->Media->BlockSize) {
      AsciiSPrint (
        Vol->Note,
        sizeof (Vol->Note),
        "BPB sector %d != device %d",
        Fat.BytesPerSector,
        Bio->Media->BlockSize
        );
    } else if (DiagFatDirLookup (&Fat, Fat.RootCluster, "EFI        ", &Cluster, &Bytes, &Attr) &&
               ((Attr & 0x10) != 0))
    {
      Vol->EfiDir = TRUE;

      if (DiagFatDirLookup (&Fat, Cluster, "BOOT       ", &BootCluster, &BootBytes, &BootAttr) &&
          ((BootAttr & 0x10) != 0))
      {
        Vol->BootDir = TRUE;

        if (DiagFatDirLookup (&Fat, BootCluster, "BOOTX64 EFI", &FileCluster, &FileBytes, &FileAttr)) {
          Vol->Loader = TRUE;
          mDiagMedia.LoaderVolumes++;
          //
          // The precise "the volume is there and simply unbound" case: this
          // volume came from a partition handle (so a file system COULD have
          // been bound to exactly this handle) and none is.  A whole-disk scan
          // cannot answer the question - its partitions may have their own
          // bound handles - so it does not claim to.
          //
          if (mDiagMedia.Block[BlockIndex].LogicalPartition &&
              !mDiagMedia.Block[BlockIndex].HasSfs)
          {
            mDiagMedia.UnboundLoaders++;
          }

          AsciiSPrint (Vol->Note, sizeof (Vol->Note), "loader %d B", FileBytes);
        }
      }
    }
  } else {
    mDiagMedia.Fat16++;
    AsciiSPrint (Vol->Note, sizeof (Vol->Note), "FAT16 - not scanned");
  }

  LogLine (
    "SSE42HV-BOOTMENU: diag volume block=%d part=%d fs=%a label=%a bytes=%d "
    "esp=%d efidir=%d bootdir=%d loader=%d note=%a",
    (UINT32)BlockIndex,
    (UINT32)Partition,
    Vol->Fat32 ? "FAT32" : "FAT16",
    Vol->Label,
    Vol->Bytes,
    Vol->EspType ? 1 : 0,
    Vol->EfiDir ? 1 : 0,
    Vol->BootDir ? 1 : 0,
    Vol->Loader ? 1 : 0,
    Vol->Note
    );

  mDiagMedia.Volumes++;
}

/**
  Read the volume boot record at Lba and, when it is FAT, record and scan it.
  A non-FAT sector is silently skipped: the MBR entries of a Linux disk are full
  of non-FAT partitions and naming each one would drown the interesting lines.

  VolumeStart is the volume's first absolute sector on its medium.  A partition
  handle reads its VBR at LBA 0, so Lba alone cannot tell the parent-disk view
  and the partition view apart; VolumeStart can.
**/
STATIC
VOID
DiagProbeAt (
  IN EFI_BLOCK_IO_PROTOCOL  *Bio,
  IN UINTN                  BlockIndex,
  IN UINT32                 Partition,
  IN BOOLEAN                EspType,
  IN UINT64                 Lba,
  IN UINT64                 VolumeStart
  )
{
  if (mDiagMedia.Volumes >= MENU_DIAG_VOL_MAX) {
    return;
  }

  if (!DiagReadBlocks (Bio, Lba, 1)) {
    return;
  }

  if ((mDiagSector[510] != 0x55) || (mDiagSector[511] != 0xAA)) {
    return;
  }

  if ((CompareMem (&mDiagSector[82], "FAT32   ", 8) != 0) &&
      (CompareMem (&mDiagSector[54], "FAT16   ", 8) != 0) &&
      (CompareMem (&mDiagSector[54], "FAT12   ", 8) != 0))
  {
    return;
  }

  DiagProbeFat (Bio, BlockIndex, Partition, EspType, Lba, VolumeStart, mDiagSector);
}

/**
  The pre-claim row for one Int13 handle, or NULL when the snapshot has none.

  The snapshot is keyed by the handle the firmware published, not by its row
  index: an index is a property of one enumeration, and the whole point of the
  record is that it survives a later enumeration that numbers the handles
  differently (or no longer publishes some of them).
**/
STATIC
CONST MENU_DIAG_BLOCK *
DiagCachedInt13Row (
  IN EFI_HANDLE  Handle
  )
{
  UINTN  Index;

  if (!mDiagPreClaimValid) {
    return NULL;
  }

  for (Index = 0; Index < mDiagPreClaim.Blocks; Index++) {
    if (mDiagPreClaim.Block[Index].IsInt13 &&
        (mDiagPreClaim.Block[Index].EfiHandle == Handle))
    {
      return &mDiagPreClaim.Block[Index];
    }
  }

  return NULL;
}

/**
  Scan one EFI_BLOCK_IO handle the way the fallback needs it: is it a partition
  or a whole disk, does it carry an MBR, a GPT or a FAT boot sector, and which
  FAT32 volumes (and loaders) are on it.

  Every read is read-only and bounded; the note field names whatever made the
  scan stop, so "no volume" and "the device could not be read" cannot be
  confused in the log.
**/
STATIC
VOID
DiagScanBlock (
  IN UINTN                  HandleIndex,
  IN EFI_HANDLE             Handle,
  IN EFI_BLOCK_IO_PROTOCOL  *Bio,
  IN BOOLEAN                HasSfs
  )
{
  MENU_DIAG_BLOCK  *Block;
  UINT8            Mbr[64];
  UINT32           BlockSize;
  UINTN            Part;
  UINT64           FirstLba;
  UINT64           LastLba;
  UINT64           EntriesLba;
  UINT64           EntryLba;
  UINT32           EntrySize;
  UINT32           EntryCount;
  UINTN            InBlock;
  BOOLEAN          Gpt;
  UINTN            VolumesBefore;
  UINTN            LoadersBefore;

  if (mDiagMedia.Blocks >= MENU_DIAG_BLOCK_MAX) {
    return;
  }

  Block = &mDiagMedia.Block[mDiagMedia.Blocks];
  ZeroMem (Block, sizeof (*Block));

  Block->Handle           = HandleIndex;
  Block->EfiHandle        = Handle;
  Block->Present          = Bio->Media->MediaPresent;
  Block->HasSfs           = HasSfs;
  Block->ReadOnly         = Bio->Media->ReadOnly;
  Block->Removable        = Bio->Media->RemovableMedia;
  Block->LogicalPartition = Bio->Media->LogicalPartition;
  Block->BlockSize        = Bio->Media->BlockSize;
  Block->MediaId          = Bio->Media->MediaId;
  Block->LastBlock        = Bio->Media->LastBlock;
  Block->Drive            = 0xFF;
  {
    UINT8  BlockDrive;

    if (MenuHandleIsInt13 (Handle, &BlockDrive)) {
      Block->Drive = BlockDrive;
    }
  }
  Block->ParentPathFp     = DiagParentPathFp (Handle);
  VolumesBefore           = mDiagMedia.Volumes;
  LoadersBefore           = mDiagMedia.LoaderVolumes;

  //
  // DiskIo on the same handle is what PartitionDxe/Fat need: a BlockIo
  // without it cannot grow a partition child, which is a different failure
  // from a wrong partition table.
  //
  {
    VOID  *DiskIo;

    DiskIo = NULL;
    if (!EFI_ERROR (gBS->HandleProtocol (Handle, &gEfiDiskIoProtocolGuid, &DiskIo)) &&
        (DiskIo != NULL))
    {
      Block->HasDiskIo = TRUE;
    }
  }

  //
  // The producer name is the fact the page exists for: the same physical stick
  // appears once as `Int13(80)` (the BIOS view) and once as
  // `PciRoot/Pci(...)/USB(...)` (the native view), and only the producer tells
  // them apart.
  //
  DiagBlockProducer (Handle, Block->Producer, sizeof (Block->Producer), &Block->IsInt13);

  //
  // After [U] the BIOS view is dead.  Re-use the pre-claim record rather than
  // reading through Int13: SeaBIOS spins forever on a transfer to a controller
  // the native stack now owns (Bochs reproduces that, and the board's own
  // confirmation says the BIOS USB path stops), and an error return would hide
  // the very view the page compares against.  The cached sector 0 is what the
  // BIOS answered before the claim, and it is what `same=` compares.
  //
  if (mDiagNativeClaimed && Block->IsInt13) {
    CONST MENU_DIAG_BLOCK  *Cached;

    Cached = DiagCachedInt13Row (Handle);
    if (Cached != NULL) {
      CopyMem (Block, Cached, sizeof (*Block));
      Block->Handle     = HandleIndex;
      Block->EfiHandle  = Handle;
      Block->CachedRead = TRUE;
      AsciiSPrint (Block->Note, sizeof (Block->Note), "cached before [U]");
      LogLine (
        "SSE42HV-BOOTMENU: diag blockio %d cached-pre-claim last=%d mbr=%d "
        "first4=%02x%02x%02x%02x prod=%a",
        (UINT32)HandleIndex,
        Block->LastBlock,
        Block->MbrSignature ? 1 : 0,
        (UINT32)Block->First4[0],
        (UINT32)Block->First4[1],
        (UINT32)Block->First4[2],
        (UINT32)Block->First4[3],
        Block->Producer
        );
      mDiagMedia.Blocks++;
      return;
    }

    Block->CachedRead = TRUE;
    Block->ReadStatus = EFI_NOT_FOUND;
    AsciiSPrint (Block->Note, sizeof (Block->Note), "not read: no pre-[U] cache");
    LogLine (
      "SSE42HV-BOOTMENU: diag blockio %d NOT read after [U] (no pre-claim cache)",
      (UINT32)HandleIndex
      );
    mDiagMedia.Blocks++;
    return;
  }

  if (!Block->Present) {
    //
    // Attempt the LBA 0 read anyway.  With no medium there is nothing to
    // describe, so the bytes are never taken as sector 0 (ReadOk stays FALSE),
    // but the status is evidence the page shows: EFI_NO_MEDIA is an empty
    // slot, DEVICE_ERROR/EFI_TIMEOUT is a transport that answered wrongly.
    //
    if ((Block->BlockSize >= 512) && (Block->BlockSize <= sizeof (mDiagSector))) {
      DiagReadBlocksStatus (Bio, 0, 1, &Block->ReadStatus);
    }

    AsciiSPrint (Block->Note, sizeof (Block->Note), "no media");
    goto Done;
  }

  BlockSize = Block->BlockSize;
  if ((BlockSize < 512) || (BlockSize > sizeof (mDiagSector))) {
    AsciiSPrint (Block->Note, sizeof (Block->Note), "block size %d unsupported", BlockSize);
    goto Done;
  }

  LogLine (
    "SSE42HV-BOOTMENU: diag blockread %d try present=%d size=%d prod=%a",
    (UINT32)HandleIndex,
    Block->Present ? 1 : 0,
    BlockSize,
    Block->Producer
    );
  if (!DiagReadBlocksStatus (Bio, 0, 1, &Block->ReadStatus)) {
    AsciiSPrint (Block->Note, sizeof (Block->Note), "read of LBA 0 failed");
    goto Done;
  }

  //
  // Capture sector 0 before any later probe can overwrite the shared buffer:
  // the MBR signature and the first four bytes are what the two views are
  // compared on.
  //
  Block->ReadOk = TRUE;
  CopyMem (Block->First4, mDiagSector, sizeof (Block->First4));
  Block->MbrSignature = (BOOLEAN)((mDiagSector[510] == 0x55) && (mDiagSector[511] == 0xAA));

  if (Block->LogicalPartition) {
    //
    // A partition handle: LBA 0 is the volume's own boot record.  Its absolute
    // start comes from the partition node, so the parent-disk MBR view of the
    // same volume (above) and this handle agree on it.
    //
    Block->Table = 3;
    DiagProbeAt (Bio, mDiagMedia.Blocks, 1, FALSE, 0, DiagPartitionStart (Handle));
    goto Done;
  }

  if ((mDiagSector[510] == 0x55) && (mDiagSector[511] == 0xAA)) {
    Gpt = (BOOLEAN)(mDiagSector[446 + 4] == 0xEE);

    if (Gpt) {
      Block->Table = 2;
      if (!DiagReadBlocks (Bio, 1, 1) || (CompareMem (mDiagSector, "EFI PART", 8) != 0)) {
        AsciiSPrint (Block->Note, sizeof (Block->Note), "GPT header not at LBA 1");
        goto Done;
      }

      EntriesLba = DiagLe64 (&mDiagSector[72]);
      EntryCount = DiagLe32 (&mDiagSector[80]);
      EntrySize  = DiagLe32 (&mDiagSector[84]);
      if ((EntrySize < 128) || (EntrySize > 4096) || (EntryCount == 0)) {
        AsciiSPrint (Block->Note, sizeof (Block->Note), "GPT entry size %d count %d", EntrySize, EntryCount);
        goto Done;
      }

      //
      // The entries live in their own block (LBA 2 on every real disk, but the
      // header is authoritative).  One entry per read at a time would need a
      // 4 KiB buffer; instead each read is one device block and an entry that
      // would straddle a block is skipped, which cannot happen for the 128-byte
      // entries the specification defines.
      //
      EntriesLba = EntriesLba & 0x00000000FFFFFFFFULL;
      if ((EntrySize & (EntrySize - 1)) != 0) {
        AsciiSPrint (Block->Note, sizeof (Block->Note), "GPT entry size %d not a power of two", EntrySize);
        goto Done;
      }

      for (Part = 0; (Part < EntryCount) && (Part < 8) && (mDiagMedia.Volumes < MENU_DIAG_VOL_MAX); Part++) {
        UINT64  Offset;
        UINTN   Index;
        BOOLEAN AllZero;
        BOOLEAN Esp;

        Offset = (UINT64)Part * EntrySize;
        if (((Offset % BlockSize) + EntrySize) > BlockSize) {
          continue;
        }

        EntryLba = EntriesLba + (Offset / BlockSize);
        if (!DiagReadBlocks (Bio, EntryLba, 1)) {
          AsciiSPrint (Block->Note, sizeof (Block->Note), "GPT entry block read failed");
          break;
        }

        InBlock = (UINTN)(Offset % BlockSize);
        AllZero = TRUE;
        for (Index = 0; Index < 16; Index++) {
          if (mDiagSector[InBlock + Index] != 0) {
            AllZero = FALSE;
            break;
          }
        }

        if (AllZero) {
          continue;                     // unused entry
        }

        FirstLba = DiagLe64 (&mDiagSector[InBlock + 32]) & 0x00000000FFFFFFFFULL;
        LastLba  = DiagLe64 (&mDiagSector[InBlock + 40]) & 0x00000000FFFFFFFFULL;
        Esp      = (BOOLEAN)(CompareMem (
                               &mDiagSector[InBlock],
                               "\x28\x73\x2A\xC1\x1F\xF8\xD2\x11\xBA\x4B\x00\xA0\xC9\x3E\xC9\x3B",
                               16
                               ) == 0);

        if ((FirstLba == 0) || (LastLba < FirstLba) || (LastLba > Block->LastBlock)) {
          continue;
        }

        Block->Partitions++;
        DiagProbeAt (Bio, mDiagMedia.Blocks, (UINT32)(Part + 1), Esp, FirstLba, FirstLba);
      }

      goto Done;
    }

    //
    // A classic MBR.  Copy the four entries out before any read can overwrite
    // the sector buffer.
    //
    Block->Table = 1;
    CopyMem (Mbr, &mDiagSector[446], sizeof (Mbr));

    for (Part = 0; (Part < 4) && (mDiagMedia.Volumes < MENU_DIAG_VOL_MAX); Part++) {
      UINT8   Type;
      UINT32  Start;
      UINT32  Count;

      Type  = Mbr[Part * 16 + 4];
      Start = DiagLe32 (&Mbr[Part * 16 + 8]);
      Count = DiagLe32 (&Mbr[Part * 16 + 12]);

      if ((Type == 0) || (Start == 0) || (Count == 0)) {
        continue;
      }

      if (Block->Partitions == 0) {
        //
        // The first real entry, kept for the page's `mbr0:` line: it is what
        // PartitionDxe would act on, so a native view whose MBR entry differs
        // from the Int13 view's is visible without a debugger.
        //
        Block->Part0Boot  = Mbr[Part * 16];
        Block->Part0Type  = Type;
        Block->Part0Start = Start;
        Block->Part0Count = Count;
      }

      Block->Partitions++;
      DiagProbeAt (Bio, mDiagMedia.Blocks, (UINT32)(Part + 1), FALSE, (UINT64)Start, (UINT64)Start);
    }

    goto Done;
  }

  //
  // No MBR signature: a superfloppy, i.e. the FAT volume starts at LBA 0.
  //
  Block->Table = 3;
  DiagProbeAt (Bio, mDiagMedia.Blocks, 0, FALSE, 0, 0);

Done:
  Block->Volumes = mDiagMedia.Volumes - VolumesBefore;
  Block->Loaders = mDiagMedia.LoaderVolumes - LoadersBefore;

  {
    CHAR8  FullPath[128];

    DiagDevicePathText (Handle, FullPath, sizeof (FullPath));
    LogLine (
      "SSE42HV-BOOTMENU: diag blockpath %d text=%a prod=%a",
      (UINT32)HandleIndex,
      FullPath,
      Block->Producer
      );
  }

  LogLine (
    "SSE42HV-BOOTMENU: diag blockio %d blocksize=%d lastblock=%d bytes=%d "
    "sfs=%d partition=%d diskio=%d table=%a parts=%d fat-volumes=%d loaders=%d "
    "mediaid=%d removable=%d read=%d readstatus=0x%lx mbr=%d "
    "first4=%02x%02x%02x%02x prod=%a note=%a",
    (UINT32)HandleIndex,
    Block->BlockSize,
    Block->LastBlock,
    MultU64x64 (Block->LastBlock + 1, (UINT64)Block->BlockSize),
    Block->HasSfs ? 1 : 0,
    Block->LogicalPartition ? 1 : 0,
    Block->HasDiskIo ? 1 : 0,
    (Block->Table == 1) ? "MBR" :
    ((Block->Table == 2) ? "GPT" : ((Block->Table == 3) ? "FAT@LBA0" : "none")),
    (UINT32)Block->Partitions,
    (UINT32)Block->Volumes,
    (UINT32)Block->Loaders,
    (UINT32)Block->MediaId,
    Block->Removable ? 1 : 0,
    Block->ReadOk ? 1 : 0,
    (UINT64)Block->ReadStatus,
    Block->MbrSignature ? 1 : 0,
    (UINT32)Block->First4[0],
    (UINT32)Block->First4[1],
    (UINT32)Block->First4[2],
    (UINT32)Block->First4[3],
    Block->Producer,
    Block->Note
    );

  mDiagMedia.Blocks++;
}

/**
  The INT13 BlockIo driver's vendor device path node.  It is the same value
  DuetPkg/Int13BlockIoDxe/Int13BlockIo.c publishes, and the same value the
  diagnostic prints as "Int13(80)"; kept here because this application cannot
  see the firmware's internal header.
**/
STATIC CONST EFI_GUID  mInt13BlockIoGuid = {
  0x6f2a9c14, 0x3b7d, 0x4e58, { 0x9a, 0x61, 0x2c, 0x84, 0x7f, 0x05, 0xd3, 0x11 }
};

//
// Which producer published a BlockIo handle.  The question `blk=11` cannot
// answer is whether those eleven handles came from the BIOS path, a native
// SATA/USB stack, or neither - the counts are per producer, not just a total.
//
#define DIAG_BLK_INT13  1
#define DIAG_BLK_USB    2
#define DIAG_BLK_ATA    3
#define DIAG_BLK_OTHER  4

STATIC
UINTN
DiagBlockKind (
  IN EFI_HANDLE  Handle
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *Node;

  Node = DevicePathFromHandle (Handle);
  while ((Node != NULL) && !IsDevicePathEnd (Node)) {
    if ((DevicePathType (Node) == HARDWARE_DEVICE_PATH) &&
        (DevicePathSubType (Node) == HW_VENDOR_DP) &&
        CompareGuid (&((VENDOR_DEVICE_PATH *) Node)->Guid, &mInt13BlockIoGuid))
    {
      return DIAG_BLK_INT13;
    }

    if (DevicePathType (Node) == MESSAGING_DEVICE_PATH) {
      switch (DevicePathSubType (Node)) {
      case MSG_USB_DP:
        return DIAG_BLK_USB;
      case MSG_ATAPI_DP:
      case MSG_SATA_DP:
      case MSG_SCSI_DP:
        return DIAG_BLK_ATA;
      default:
        break;
      }
    }

    Node = NextDevicePathNode (Node);
  }

  return DIAG_BLK_OTHER;
}

/**
  The 00:1d function-0..7 presence mask, read through the root bridge's own
  config cycle - the same read the diagnostic's `1d fn0-7=` line uses, so the
  two screens are directly comparable.  `P` is a vendor id other than 0xFFFF,
  `-` is 0xFFFF.

  *Valid is set only when a root bridge actually performed the read: an
  all-absent mask is evidence ("the bus answers, the device does not"), a
  failed read is not, and the caller prints `?` for the latter.
**/
STATIC
UINT8
DiagPci1dMask (
  OUT BOOLEAN  *Valid
  )
{
  EFI_HANDLE                       *Handles;
  UINTN                            Count;
  UINTN                            Index;
  UINTN                            Function;
  EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL  *RootBridge;
  UINT16                           Vendor;
  UINT8                            Mask;

  *Valid = FALSE;
  Mask   = 0;
  Handles = NULL;
  Count   = 0;
  if (EFI_ERROR (gBS->LocateHandleBuffer (
                        ByProtocol,
                        &gEfiPciRootBridgeIoProtocolGuid,
                        NULL,
                        &Count,
                        &Handles
                        )))
  {
    return 0;
  }

  for (Index = 0; Index < Count; Index++) {
    RootBridge = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (
                          Handles[Index],
                          &gEfiPciRootBridgeIoProtocolGuid,
                          (VOID **) &RootBridge
                          )) ||
        (RootBridge == NULL))
    {
      continue;
    }

    for (Function = 0; Function < 8; Function++) {
      Vendor = 0xFFFF;
      if (EFI_ERROR (RootBridge->Pci.Read (
                                   RootBridge,
                                   EfiPciWidthUint16,
                                   EFI_PCI_ADDRESS (0, 0x1D, Function, 0),
                                   1,
                                   &Vendor
                                   )))
      {
        continue;
      }
      *Valid = TRUE;
      if (Vendor != 0xFFFF) {
        Mask |= (UINT8) (1u << Function);
      }
    }
  }

  FreePool (Handles);
  return Mask;
}

/**
  "PPPP---P" for the mask, or "????????" when Valid is FALSE (no root bridge
  answered the read).  Kept in one place so the COM1 line, the [D] page and the
  diagnostic's own page use the same eight characters.
**/
STATIC
CONST CHAR8 *
DiagMaskText (
  IN UINT8    Mask,
  IN BOOLEAN  Valid,
  OUT CHAR8   *Text
  )
{
  UINTN  Function;

  for (Function = 0; Function < 8; Function++) {
    if (!Valid) {
      Text[Function] = '?';
    } else {
      Text[Function] = (((Mask >> Function) & 1u) != 0) ? 'P' : '-';
    }
  }
  Text[8] = '\0';
  return Text;
}

/**
  Refresh the media half of the diagnosis: how many SimpleFileSystem handles
  the firmware published, how many EFI_BLOCK_IO handles, and what the block
  devices carry.  Called from EnumerateEntries(), so every rescan refreshes it,
  and again when the detail screen is opened.
**/
STATIC
VOID
DiagGatherMedia (
  VOID
  )
{
  EFI_HANDLE  *Handles;
  UINTN       Count;
  UINTN       Index;
  UINTN       CacheIndex;
  UINTN       Cached;
  MENU_DIAG_BLOCK  *Block;

  mDiagMedia.BlockHandles  = 0;
  mDiagMedia.BlockSkipped  = 0;
  mDiagMedia.DiskHandles   = CountHandles (&gEfiDiskIoProtocolGuid);
  mDiagMedia.PartitionHandles = 0;
  mDiagMedia.BlockInt13    = 0;
  mDiagMedia.BlockUsb      = 0;
  mDiagMedia.BlockAta      = 0;
  mDiagMedia.BlockOther    = 0;
  mDiagMedia.Blocks        = 0;
  mDiagMedia.LiveRows      = 0;
  mDiagMedia.CachedRows    = 0;
  mDiagMedia.Gather++;
  mDiagMedia.Volumes       = 0;
  mDiagMedia.Fat32         = 0;
  mDiagMedia.Fat16         = 0;
  mDiagMedia.LoaderVolumes = 0;
  mDiagMedia.UnboundLoaders = 0;
  mDiagMedia.Entries       = mEntryCount;

  //
  // The PCI question, answered on the same screen as the volume question:
  // did the firmware publish any PciIo handle at all, and does its own config
  // cycle see the five ICH7 USB functions at 00:1d?
  //
  mDiagMedia.PciIoHandles = CountHandles (&gEfiPciIoProtocolGuid);
  mDiagMedia.Mask1d       = DiagPci1dMask (&mDiagMedia.Mask1dValid);
  {
    CHAR8  MaskText[9];

    LogLine (
      "SSE42HV-BOOTMENU: VOLDIAG pci: PciIo=%d 1d fn0-7=%a valid=%d",
      (UINT32) mDiagMedia.PciIoHandles,
      DiagMaskText (mDiagMedia.Mask1d, mDiagMedia.Mask1dValid, MaskText),
      mDiagMedia.Mask1dValid ? 1 : 0
      );
  }

  ZeroMem (mDiagMedia.Block, sizeof (mDiagMedia.Block));
  ZeroMem (mDiagMedia.Vol, sizeof (mDiagMedia.Vol));

  //
  // After [U] the Int13 blocks are shown from the pre-claim snapshot (see
  // DiagScanBlock).  Their volumes are still real, so the volume list and its
  // counts start from that snapshot and the live native scan adds to them;
  // otherwise the page would claim the BIOS volumes disappeared when only
  // their read path did.
  //
  if (mDiagNativeClaimed && mDiagPreClaimValid) {
    mDiagMedia.Volumes        = mDiagPreClaim.Volumes;
    mDiagMedia.Fat32          = mDiagPreClaim.Fat32;
    mDiagMedia.Fat16          = mDiagPreClaim.Fat16;
    mDiagMedia.LoaderVolumes  = mDiagPreClaim.LoaderVolumes;
    mDiagMedia.UnboundLoaders = mDiagPreClaim.UnboundLoaders;
    CopyMem (mDiagMedia.Vol, mDiagPreClaim.Vol, sizeof (mDiagMedia.Vol));
  }

  Handles = NULL;
  Count   = 0;
  if (!EFI_ERROR (gBS->LocateHandleBuffer (
                        ByProtocol,
                        &gEfiSimpleFileSystemProtocolGuid,
                        NULL,
                        &Count,
                        &Handles
                        )))
  {
    mDiagMedia.SfsHandles = Count;
    FreePool (Handles);
  }

  Handles = NULL;
  Count   = 0;
  if (!EFI_ERROR (gBS->LocateHandleBuffer (
                        ByProtocol,
                        &gEfiBlockIoProtocolGuid,
                        NULL,
                        &Count,
                        &Handles
                        )))
  {
    mDiagMedia.BlockHandles = Count;

    for (Index = 0; Index < Count; Index++) {
      EFI_BLOCK_IO_PROTOCOL           *Bio;
      EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *SimpleFs;
      BOOLEAN                         HasSfs;

      Bio     = NULL;
      SimpleFs = NULL;
      HasSfs  = FALSE;

      //
      // Count every producer, including the handles beyond the table limit:
      // the per-driver counts must sum to BlockHandles even when the display
      // table is full.
      //
      switch (DiagBlockKind (Handles[Index])) {
      case DIAG_BLK_INT13: mDiagMedia.BlockInt13++; break;
      case DIAG_BLK_USB:   mDiagMedia.BlockUsb++;   break;
      case DIAG_BLK_ATA:   mDiagMedia.BlockAta++;   break;
      default:             mDiagMedia.BlockOther++; break;
      }

      if (mDiagMedia.Blocks >= MENU_DIAG_BLOCK_MAX) {
        continue;
      }

      if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&Bio)) ||
          (Bio == NULL))
      {
        //
        // Named, never silent: a BlockIo handle that cannot be read is counted
        // so the BLOCKS line can say why fewer rows than handles are listed.
        //
        mDiagMedia.BlockSkipped++;
        continue;
      }

      if (!EFI_ERROR (gBS->HandleProtocol (
                            Handles[Index],
                            &gEfiSimpleFileSystemProtocolGuid,
                            (VOID **)&SimpleFs
                            )))
      {
        HasSfs = TRUE;
      }

      if ((Bio->Media != NULL) && Bio->Media->LogicalPartition) {
        mDiagMedia.PartitionHandles++;
      }

      DiagScanBlock (Index, Handles[Index], Bio, HasSfs);
    }

    mDiagMedia.LiveRows = mDiagMedia.Blocks;

    //
    // The live walk above is the CURRENT handle set: a handle the native claim
    // published is listed because it is in the database now, not because a
    // previous gather saw it.  What the live walk cannot do is show a handle the
    // firmware has STOPPED publishing - and the pre-claim Int13 record is
    // exactly the case that matters, because after [U] the BIOS path that
    // produced those handles is gone.  So append every cached Int13 row whose
    // handle is no longer in the live list.  The row says why it is there and is
    // not counted in BlockHandles: the live total stays the live total, and the
    // BIOS view survives a handle-list change instead of silently vanishing.
    //
    Cached = 0;
    if (mDiagNativeClaimed && mDiagPreClaimValid) {
      for (CacheIndex = 0; CacheIndex < mDiagPreClaim.Blocks; CacheIndex++) {
        CONST MENU_DIAG_BLOCK  *Pre;
        BOOLEAN                StillLive;

        Pre = &mDiagPreClaim.Block[CacheIndex];
        if (!Pre->IsInt13) {
          continue;
        }

        StillLive = FALSE;
        for (Index = 0; Index < Count; Index++) {
          if (Handles[Index] == Pre->EfiHandle) {
            StillLive = TRUE;
            break;
          }
        }

        if (StillLive) {
          continue;
        }

        if (mDiagMedia.Blocks >= MENU_DIAG_BLOCK_MAX) {
          LogLine (
            "SSE42HV-BOOTMENU: diag blockio %d cached-pre-claim row DROPPED - table full",
            (UINT32)mDiagMedia.Blocks
            );
          break;
        }

        Block = &mDiagMedia.Block[mDiagMedia.Blocks];
        CopyMem (Block, Pre, sizeof (*Block));
        Block->Handle     = mDiagMedia.Blocks;
        Block->CachedRead = TRUE;
        AsciiSPrint (Block->Note, sizeof (Block->Note),
                     "cached before [U], handle gone");
        LogLine (
          "SSE42HV-BOOTMENU: diag blockio %d cached-pre-claim HANDLE GONE "
          "last=%d mbr=%d first4=%02x%02x%02x%02x prod=%a",
          (UINT32)mDiagMedia.Blocks,
          Block->LastBlock,
          Block->MbrSignature ? 1 : 0,
          (UINT32)Block->First4[0],
          (UINT32)Block->First4[1],
          (UINT32)Block->First4[2],
          (UINT32)Block->First4[3],
          Block->Producer
          );
        mDiagMedia.Blocks++;
        mDiagMedia.CachedRows++;
        Cached++;
      }
    }

    LogLine (
      "SSE42HV-BOOTMENU: diag gather #%d live=%d rows=%d cached=%d skipped=%d",
      (UINT32)mDiagMedia.Gather,
      (UINT32)Count,
      (UINT32)mDiagMedia.LiveRows,
      (UINT32)Cached,
      (UINT32)mDiagMedia.BlockSkipped
      );
    FreePool (Handles);

    LogLine (
      "SSE42HV-BOOTMENU: VOLDIAG blockio drivers: int13=%d usb=%d ata=%d other=%d total=%d",
      (UINT32) mDiagMedia.BlockInt13,
      (UINT32) mDiagMedia.BlockUsb,
      (UINT32) mDiagMedia.BlockAta,
      (UINT32) mDiagMedia.BlockOther,
      (UINT32) mDiagMedia.BlockHandles
      );
    if ((mDiagMedia.BlockInt13 + mDiagMedia.BlockUsb + mDiagMedia.BlockAta +
         mDiagMedia.BlockOther) != mDiagMedia.BlockHandles)
    {
      //
      // Cannot happen by construction (the classification runs before every
      // `continue`), but a page whose counts do not add up is a defect and must
      // be named, not printed as if it were fine.
      //
      LogLine (
        "SSE42HV-BOOTMENU: VOLDIAG blockio COUNT MISMATCH: %d classified of %d",
        (UINT32)(mDiagMedia.BlockInt13 + mDiagMedia.BlockUsb +
                 mDiagMedia.BlockAta + mDiagMedia.BlockOther),
        (UINT32)mDiagMedia.BlockHandles
        );
    }

    LogLine ("SSE42HV-BOOTMENU: diag gather handle buffer freed");
  }

  //
  // The verdict, in the order that makes the difference visible: a loader on a
  // volume nobody bound is NOT the same failure as a firmware that enumerated
  // no filesystem at all, and neither is the same as a volume that simply does
  // not carry a loader.  The last case ("self-only") is the CI image: the only
  // BOOTX64.EFI on the medium is this menu itself, which the list skips.
  //
  if ((mDiagMedia.SfsHandles == 0) && (mDiagMedia.BlockHandles == 0)) {
    AsciiSPrint (mDiagMedia.Verdict, sizeof (mDiagMedia.Verdict), "no-storage");
    AsciiSPrint (
      mDiagMedia.EmptyStatus,
      sizeof (mDiagMedia.EmptyStatus),
      "No storage: blk=%d disk=%d sfs=%d part=%d - press [D]",
      (UINT32) mDiagMedia.BlockHandles,
      (UINT32) mDiagMedia.DiskHandles,
      (UINT32) mDiagMedia.SfsHandles,
      (UINT32) mDiagMedia.PartitionHandles
      );
  } else if (mDiagMedia.UnboundLoaders != 0) {
    AsciiSPrint (mDiagMedia.Verdict, sizeof (mDiagMedia.Verdict), "unbound-loader");
    AsciiSPrint (
      mDiagMedia.EmptyStatus,
      sizeof (mDiagMedia.EmptyStatus),
      "FAT32 volume unbound: blk=%d disk=%d sfs=%d part=%d - press [D]",
      (UINT32) mDiagMedia.BlockHandles,
      (UINT32) mDiagMedia.DiskHandles,
      (UINT32) mDiagMedia.SfsHandles,
      (UINT32) mDiagMedia.PartitionHandles
      );
  } else if (mDiagMedia.LoaderVolumes == 0) {
    AsciiSPrint (mDiagMedia.Verdict, sizeof (mDiagMedia.Verdict), "no-loader");
    AsciiSPrint (
      mDiagMedia.EmptyStatus,
      sizeof (mDiagMedia.EmptyStatus),
      "No bootable loader: blk=%d disk=%d sfs=%d part=%d - press [D]",
      (UINT32) mDiagMedia.BlockHandles,
      (UINT32) mDiagMedia.DiskHandles,
      (UINT32) mDiagMedia.SfsHandles,
      (UINT32) mDiagMedia.PartitionHandles
      );
  } else if (mDiagMedia.Entries == 0) {
    AsciiSPrint (mDiagMedia.Verdict, sizeof (mDiagMedia.Verdict), "self-only");
    AsciiSPrint (
      mDiagMedia.EmptyStatus,
      sizeof (mDiagMedia.EmptyStatus),
      "Only this menu's own loader - blk=%d disk=%d sfs=%d opened=%d; reboot for new",
      (UINT32) mDiagMedia.BlockHandles,
      (UINT32) mDiagMedia.DiskHandles,
      (UINT32) mDiagMedia.SfsHandles,
      (UINT32) mDiagMedia.OpenedCount
      );
  } else {
    AsciiSPrint (mDiagMedia.Verdict, sizeof (mDiagMedia.Verdict), "media");
    AsciiSPrint (
      mDiagMedia.EmptyStatus,
      sizeof (mDiagMedia.EmptyStatus),
      "No bootable entry: blk=%d disk=%d sfs=%d opened=%d - press [D]",
      (UINT32) mDiagMedia.BlockHandles,
      (UINT32) mDiagMedia.DiskHandles,
      (UINT32) mDiagMedia.SfsHandles,
      (UINT32) mDiagMedia.OpenedCount
      );
  }

  LogLine (
    "SSE42HV-BOOTMENU: diag media sfs_handles=%d block_handles=%d volumes_opened=%d "
    "entries=%d fat32=%d fat16=%d loader=%d unbound=%d verdict=%a",
    (UINT32)mDiagMedia.SfsHandles,
    (UINT32)mDiagMedia.BlockHandles,
    (UINT32)mDiagMedia.OpenedCount,
    (UINT32)mDiagMedia.Entries,
    (UINT32)mDiagMedia.Fat32,
    (UINT32)mDiagMedia.Fat16,
    (UINT32)mDiagMedia.LoaderVolumes,
    (UINT32)mDiagMedia.UnboundLoaders,
    mDiagMedia.Verdict
    );
}

/**
  The status line's "nothing found" sentence: the specific one when the media
  scan can name the cause, the plain instruction otherwise.
**/
STATIC
CONST CHAR8 *
DiagEmptyStatus (
  VOID
  )
{
  if (mDiagMedia.EmptyStatus[0] == '\0') {
    return "No bootable entry - reboot with the medium inserted (R re-walks only)";
  }

  return mDiagMedia.EmptyStatus;
}

/**
  Read the GUEST's CPUID.01H:ECX from the record the driver publishes
  (Sse42HvCpuidEvidence.h).

  This is the second half of the [D] label fix.  The CPUID word this menu reads
  itself is the HOST's - the page runs before any guest exists - and printing
  it next to the driver's policy names made two different things look like one.
  The driver computes the guest word in one place (CpuidGuestEcx, the same
  function the VM-exit handler uses) and publishes it here; this function only
  validates and copies it, never re-derives it, so the page cannot invent a
  guest word the handler would not produce.

  Read at DiagGatherCpu() time, i.e. after StartHypervisor() has run the
  driver's entry point, where the record is published.  A missing or malformed
  record leaves GuestValid FALSE and the page says "not published"; it never
  falls back to the host word.
**/
STATIC
VOID
DiagGatherGuestCpuid (
  VOID
  )
{
  EFI_STATUS               Status;
  UINTN                    Size;
  UINT32                   Attributes;
  EFI_GUID                 EvidenceGuid = SSE42HV_CPUID1_EVIDENCE_GUID;
  SSE42HV_CPUID1_EVIDENCE  Evidence;

  mDiagCpu.GuestValid   = FALSE;
  mDiagCpu.GuestEcx     = 0;
  mDiagCpu.GuestHostEcx = 0;

  Size = sizeof (Evidence);
  ZeroMem (&Evidence, sizeof (Evidence));
  Status = gRT->GetVariable (
                  SSE42HV_CPUID1_EVIDENCE_VARIABLE,
                  &EvidenceGuid,
                  &Attributes,
                  &Size,
                  &Evidence
                  );
  if (EFI_ERROR (Status) || (Size != sizeof (Evidence)) ||
      (Evidence.Signature != SSE42HV_CPUID1_EVIDENCE_SIGNATURE))
  {
    LogLine (
      "SSE42HV-BOOTMENU: diag guest-cpuid1 not published (%r, size=%d) - the "
      "driver did not reach its launch decision; [D] prints no guest word",
      Status,
      (UINT32)Size
      );
    return;
  }

  mDiagCpu.GuestValid   = TRUE;
  mDiagCpu.GuestEcx     = Evidence.GuestEcx;
  mDiagCpu.GuestHostEcx = Evidence.HostEcx;
  LogLine (
    "SSE42HV-BOOTMENU: diag guest-cpuid1 ecx=0x%08x (host 0x%08x) "
    "x2apic=%d - published by the driver, not read by the menu",
    mDiagCpu.GuestEcx,
    mDiagCpu.GuestHostEcx,
    (mDiagCpu.GuestEcx & BIT21) ? 1 : 0
    );
}

/**
  The CPU half: CPUID, the brand string, and IA32_FEATURE_CONTROL.  Read-only;
  the MSR read is guarded by the VMX bit because the MSR does not exist
  without it (SDM Vol. 3, 2.2.1) and an unguarded rdmsr would #GP.
**/
STATIC
VOID
DiagGatherCpu (
  VOID
  )
{
  UINT32  MaxLeaf;
  UINT32  MaxExt;
  UINT32  Eax;
  UINT32  Ebx;
  UINT32  Ecx;
  UINT32  Edx;
  UINT32  BaseFamily;
  UINT32  BaseModel;
  UINTN   Index;
  UINTN   Cell;
  CHAR8   Bits[96];
  CHAR8   EdxBits[64];

  ZeroMem (&mDiagCpu, sizeof (mDiagCpu));

  //
  // The guest word first: it is an independent fact (published by the driver),
  // and the early return below must not lose it when CPUID.1 itself is absent.
  //
  DiagGatherGuestCpuid ();

  AsmCpuid (0, &MaxLeaf, &Ebx, &Ecx, &Edx);
  mDiagCpu.MaxLeaf = MaxLeaf;
  mDiagCpu.Cpuid1  = (BOOLEAN)(MaxLeaf >= 1);

  if (!mDiagCpu.Cpuid1) {
    LogLine ("SSE42HV-BOOTMENU: diag cpu max-basic-leaf=%d - CPUID.1 is absent", (UINT32)MaxLeaf);
    return;
  }

  AsmCpuid (1, &Eax, &Ebx, &mDiagCpu.Ecx, &mDiagCpu.Edx);

  BaseFamily = (Eax >> 8) & 0xF;
  BaseModel  = (Eax >> 4) & 0xF;
  mDiagCpu.Family = BaseFamily;
  mDiagCpu.Model  = BaseModel;
  if (BaseFamily == 0xF) {
    mDiagCpu.Family += (Eax >> 20) & 0xFF;
  }

  if ((mDiagCpu.Family == 6) || (mDiagCpu.Family == 0xF)) {
    mDiagCpu.Model += ((Eax >> 16) & 0xF) << 4;
  }

  mDiagCpu.Stepping = Eax & 0xF;
  mDiagCpu.Vmx      = (BOOLEAN)((mDiagCpu.Ecx & BIT5) != 0);

  AsmCpuid (0x80000000, &MaxExt, &Ebx, &Ecx, &Edx);
  if (MaxExt >= 0x80000004) {
    for (Index = 0; Index < 3; Index++) {
      AsmCpuid ((UINT32)(0x80000002 + Index), &Eax, &Ebx, &Ecx, &Edx);
      CopyMem (&mDiagCpu.Brand[Index * 16 + 0],  &Eax, 4);
      CopyMem (&mDiagCpu.Brand[Index * 16 + 4],  &Ebx, 4);
      CopyMem (&mDiagCpu.Brand[Index * 16 + 8],  &Ecx, 4);
      CopyMem (&mDiagCpu.Brand[Index * 16 + 12], &Edx, 4);
    }

    mDiagCpu.Brand[48] = '\0';

    //
    // The brand string is space-padded and often has runs of spaces; keep it
    // verbatim (it is the CPU's own answer) but drop trailing blanks.
    //
    Cell = AsciiStrLen (mDiagCpu.Brand);
    while ((Cell > 0) && (mDiagCpu.Brand[Cell - 1] == ' ')) {
      mDiagCpu.Brand[--Cell] = '\0';
    }
  } else {
    AsciiSPrint (mDiagCpu.Brand, sizeof (mDiagCpu.Brand), "unknown (no leaf 0x80000004)");
  }

  if (mDiagCpu.Vmx) {
    mDiagCpu.FeatureControl     = AsmReadMsr64 (MENU_MSR_FEATURE_CONTROL);
    mDiagCpu.FeatureControlRead = TRUE;
  }

  DiagFormatBits (mDiagCpu.Ecx, mDiagEcxBits, ARRAY_SIZE (mDiagEcxBits), Bits, sizeof (Bits));
  DiagFormatBits (mDiagCpu.Edx, mDiagEdxBits, ARRAY_SIZE (mDiagEdxBits), EdxBits, sizeof (EdxBits));

  LogLine (
    "SSE42HV-BOOTMENU: diag cpu family=%d model=0x%x stepping=0x%x brand=%a",
    mDiagCpu.Family, mDiagCpu.Model, mDiagCpu.Stepping, mDiagCpu.Brand
    );
  LogLine (
    "SSE42HV-BOOTMENU: diag cpuid1 ecx=0x%08x edx=0x%08x bits=%a",
    mDiagCpu.Ecx, mDiagCpu.Edx, Bits
    );
  LogLine (
    "SSE42HV-BOOTMENU: diag cpuid1-edx bits=%a",
    EdxBits
    );

  if (mDiagCpu.FeatureControlRead) {
    LogLine (
      "SSE42HV-BOOTMENU: diag feature-control msr=0x3a value=0x%lx lock=%d "
      "vmx-inside-smx=%d vmx-outside-smx=%d",
      mDiagCpu.FeatureControl,
      (UINT32)(mDiagCpu.FeatureControl & BIT0),
      (UINT32)((mDiagCpu.FeatureControl & BIT1) >> 1),
      (UINT32)((mDiagCpu.FeatureControl & BIT2) >> 2)
      );
  } else {
    LogLine (
      "SSE42HV-BOOTMENU: diag feature-control msr=0x3a not-read - CPUID.1:ECX[5]=0, "
      "so IA32_FEATURE_CONTROL does not exist on this CPU"
      );
  }

  //
  // What the emulator promises a guest (Cpuid.c's CPUID.01H policy), stated
  // next to the host's own feature word: the two lines together are what makes
  // a mismatch visible instead of a guess.
  //
  // x2APIC is NOT a constant of this policy.  It is a platform claim decided by
  // the profile (ApicX2ApicPlatformLocked), so it is printed from the guest
  // word the driver published - the same decision CPUID.1:ECX[21] comes from.
  // Before this record existed the line said "x2apic=faked" unconditionally,
  // which is false in the shipped xAPIC profile and cost a whole investigation:
  // a reader decoded the host hex, saw bit 21 clear, and could not tell whether
  // the line or the word was the lie.  "profile" here means "not published
  // yet", never "guessed".
  //
  LogLine (
    "SSE42HV-BOOTMENU: diag emulator-guest-policy vmx=hidden pdcm=hidden "
    "pcid=hidden tsc_deadline=hidden sse41=1 sse42=1 popcnt=1 xsave=1 "
    "osxsave=cr4 x2apic=%a hypervisor-bit=1",
    mDiagCpu.GuestValid
      ? ((mDiagCpu.GuestEcx & BIT21) ? "1" : "0")
      : "profile(not-published)"
    );
}

/**
  Decide why the hypervisor is not active, in the order that separates the
  causes, and write the sentence the status block shows plus the two lines the
  detail page shows.  Every branch names a fact that was measured, never an
  inference from the family/model.
**/
STATIC
VOID
DiagBuildVerdict (
  VOID
  )
{
  UINT64  FeatureControl;
  UINT64  Locked;
  UINT64  InsideSmx;
  UINT64  OutsideSmx;
  CHAR8   StatusName[24];

  mDiagBannerGfx[0]   = '\0';
  mDiagBannerShort[0] = '\0';
  mDiagCause[0]       = '\0';
  mDiagCauseText[0]   = '\0';
  mDiagMsrText[0]     = '\0';
  mDiagAction1[0]     = '\0';
  mDiagAction2[0]     = '\0';

  AsciiSPrint (StatusName, sizeof (StatusName), "%r", mDiagDriver.Status);

  if (HypervisorActive ()) {
    AsciiSPrint (mDiagCause, sizeof (mDiagCause), "active");
    AsciiSPrint (
      mDiagBannerGfx,
      sizeof (mDiagBannerGfx),
      "hypervisor: ACTIVE - KAT passed, VMXON done, S3 policy applied"
      );
    AsciiSPrint (
      mDiagBannerShort,
      sizeof (mDiagBannerShort),
      "ACTIVE - KAT passed, VMXON done, S3 policy applied"
      );
    AsciiSPrint (
      mDiagCauseText,
      sizeof (mDiagCauseText),
      "the driver's protocol is installed"
      );
    AsciiSPrint (
      mDiagAction1,
      sizeof (mDiagAction1),
      "nothing to do: the driver's protocol is installed"
      );
    LogLine ("SSE42HV-BOOTMENU: diag hypervisor active=1 cause=active");
    return;
  }

  FeatureControl = mDiagCpu.FeatureControl;
  Locked         = FeatureControl & BIT0;
  InsideSmx      = (FeatureControl & BIT1) >> 1;
  OutsideSmx     = (FeatureControl & BIT2) >> 2;

  if (mDiagRefusalSeen) {
    //
    // The driver published its own reason: that beats every inference this
    // application could make from CPUID or the MSR.  The stage name is short
    // enough for the status row; the verbatim sentence goes on the alert band
    // and on page 1 of [D].
    //
    AsciiSPrint (mDiagCause, sizeof (mDiagCause), "driver-refused");
    AsciiSPrint (
      mDiagBannerGfx,
      sizeof (mDiagBannerGfx),
      "hypervisor: NOT ACTIVE - driver refused: %a ([D])",
      mDiagRefusal->StageName
      );
    AsciiSPrint (
      mDiagBannerShort,
      sizeof (mDiagBannerShort),
      "driver refused: %a - press [D]",
      mDiagRefusal->StageName
      );
    AsciiSPrint (mDiagCauseText, sizeof (mDiagCauseText), "%a", mDiagRefusal->StageName);
    AsciiSPrint (
      mDiagAction1,
      sizeof (mDiagAction1),
      "the driver refused before installing its protocol"
      );
    AsciiSPrint (
      mDiagAction2,
      sizeof (mDiagAction2),
      "press [D] for its sentence and the raw values"
      );
    LogLine (
      "SSE42HV-BOOTMENU: diag hypervisor active=0 cause=driver-refused stage=%a",
      mDiagRefusal->StageName
      );
    return;
  }

  if (!mDiagCpu.Cpuid1) {
    AsciiSPrint (mDiagCause, sizeof (mDiagCause), "no-cpuid1");
    AsciiSPrint (
      mDiagBannerGfx,
      sizeof (mDiagBannerGfx),
      "hypervisor: NOT ACTIVE - CPUID.1 is absent on this CPU ([D] for the facts)"
      );
    AsciiSPrint (
      mDiagBannerShort,
      sizeof (mDiagBannerShort),
      "no CPUID.1 on this CPU - [D] for details"
      );
    AsciiSPrint (
      mDiagCauseText,
      sizeof (mDiagCauseText),
      "this CPU does not implement CPUID.1, so it cannot claim VT-x"
      );
    AsciiSPrint (
      mDiagAction1,
      sizeof (mDiagAction1),
      "this CPU does not implement CPUID.1, so the driver has no VT-x bit to gate on"
      );
    AsciiSPrint (
      mDiagAction2,
      sizeof (mDiagAction2),
      "the driver only installs on a GenuineIntel VT-x part"
      );
  } else if (!mDiagCpu.Vmx) {
    AsciiSPrint (mDiagCause, sizeof (mDiagCause), "no-vmx");
    AsciiSPrint (
      mDiagBannerGfx,
      sizeof (mDiagBannerGfx),
      "hypervisor: NOT ACTIVE - CPUID.1:ECX[5]=0: this CPU/firmware exposes no VT-x ([D])"
      );
    AsciiSPrint (
      mDiagBannerShort,
      sizeof (mDiagBannerShort),
      "CPUID.1:ECX[5]=0: no Intel VT-x - [D] for details"
      );
    AsciiSPrint (
      mDiagCauseText,
      sizeof (mDiagCauseText),
      "CPUID.1:ECX[5]=0: the CPU/firmware claims no Intel VT-x"
      );
    AsciiSPrint (
      mDiagAction1,
      sizeof (mDiagAction1),
      "the CPU does not claim Intel VT-x, so the driver refuses before VMXON"
      );
    AsciiSPrint (
      mDiagAction2,
      sizeof (mDiagAction2),
      "on mobile parts check the BIOS VT-x toggle; the driver's log names the gate"
      );
  } else if (mDiagCpu.FeatureControlRead && (Locked != 0) && (OutsideSmx == 0)) {
    AsciiSPrint (mDiagCause, sizeof (mDiagCause), "msr-locked");
    AsciiSPrint (
      mDiagBannerGfx,
      sizeof (mDiagBannerGfx),
      "hypervisor: NOT ACTIVE - MSR 0x3A=0x%lx LOCKED off: enable VT-x in BIOS setup ([D])",
      FeatureControl
      );
    AsciiSPrint (
      mDiagBannerShort,
      sizeof (mDiagBannerShort),
      "MSR 0x3A=0x%lx LOCKED off: enable VT-x in BIOS setup",
      FeatureControl
      );
    AsciiSPrint (
      mDiagCauseText,
      sizeof (mDiagCauseText),
      "IA32_FEATURE_CONTROL is locked with VMX-outside-SMX clear (VT-x off)"
      );
    AsciiSPrint (
      mDiagMsrText,
      sizeof (mDiagMsrText),
      "locked, VT-x off: a wrmsr cannot change it"
      );
    AsciiSPrint (
      mDiagAction1,
      sizeof (mDiagAction1),
      "enable \"Intel(R) Virtualization Technology\" in the BIOS setup, then reboot"
      );
    AsciiSPrint (
      mDiagAction2,
      sizeof (mDiagAction2),
      // No bit and no provenance in this static line: the menu cannot know
      // either, and a hard-coded "CMOS bit 7 of 0xAA" was a per-board claim
      // printed on every board.  The bit, and whether it was DERIVED from this
      // ROM or INFERRED from a later BIOS, come from the driver's refusal
      // record, whose sentence [D] prints verbatim (docs/CMOS_TOGGLE_DESIGN.md
      // section 8; the two words are SSE42HV_BOOT_VTX_DERIVED_WORD and
      // SSE42HV_BOOT_VTX_INFERRED_WORD in Sse42HvBootText.h).
      "a wrmsr cannot help - the BIOS setup VT-x bit is the same toggle ([D])"
      );
  } else if (mDiagCpu.FeatureControlRead && (Locked == 0)) {
    AsciiSPrint (mDiagCause, sizeof (mDiagCause), "msr-unlocked");
    AsciiSPrint (
      mDiagBannerGfx,
      sizeof (mDiagBannerGfx),
      "hypervisor: NOT ACTIVE - MSR 0x3A=0x%lx unlocked, driver returned %a ([D])",
      FeatureControl,
      StatusName
      );
    AsciiSPrint (
      mDiagBannerShort,
      sizeof (mDiagBannerShort),
      "MSR 0x3A=0x%lx unlocked but the driver refused - [D]",
      FeatureControl
      );
    AsciiSPrint (
      mDiagCauseText,
      sizeof (mDiagCauseText),
      "IA32_FEATURE_CONTROL is unlocked (0x%lx), yet the driver refused",
      FeatureControl
      );
    AsciiSPrint (
      mDiagMsrText,
      sizeof (mDiagMsrText),
      "unlocked, never programmed: VT-x can still be enabled by a wrmsr"
      );
    AsciiSPrint (
      mDiagAction1,
      sizeof (mDiagAction1),
      "IA32_FEATURE_CONTROL is unlocked, so the driver could enable VT-x itself"
      );
    AsciiSPrint (
      mDiagAction2,
      sizeof (mDiagAction2),
      "it refused for another reason: its serial log names the exact gate"
      );
  } else {
    AsciiSPrint (mDiagCause, sizeof (mDiagCause), "driver-refused");
    AsciiSPrint (
      mDiagBannerGfx,
      sizeof (mDiagBannerGfx),
      "hypervisor: NOT ACTIVE - MSR 0x3A=0x%lx OK (inside-SMX=%ld), driver returned %a ([D])",
      FeatureControl,
      InsideSmx,
      StatusName
      );
    AsciiSPrint (
      mDiagBannerShort,
      sizeof (mDiagBannerShort),
      "driver returned %a with VT-x available - [D]",
      StatusName
      );
    AsciiSPrint (
      mDiagCauseText,
      sizeof (mDiagCauseText),
      "the VT-x gate is open (MSR 0x%lx), yet the driver returned %a",
      FeatureControl,
      StatusName
      );
    AsciiSPrint (
      mDiagMsrText,
      sizeof (mDiagMsrText),
      "VMX outside SMX is available: the VT-x gate itself is open"
      );
    AsciiSPrint (
      mDiagAction1,
      sizeof (mDiagAction1),
      "the VT-x gate is open, so the refusal came from a later gate"
      );
    AsciiSPrint (
      mDiagAction2,
      sizeof (mDiagAction2),
      "the driver's own serial log names it; this menu only sees its status"
      );
  }

  LogLine (
    "SSE42HV-BOOTMENU: diag hypervisor active=0 cause=%a driver=%a loaded=%d "
    "reason=%a",
    mDiagCause,
    StatusName,
    mDiagDriver.Loaded ? 1 : 0,
    mDiagDriver.Reason
    );
  LogLine ("SSE42HV-BOOTMENU: diag action \"%a\" / \"%a\"", mDiagAction1, mDiagAction2);
}

/**
  Copy Text into Out, shortened with a trailing "..." at a word boundary when it
  does not fit.  Used for the one-line alert band; the detail screen wraps the
  full sentence instead of shortening it.
**/
STATIC
VOID
DiagFitText (
  IN  CONST CHAR8  *Text,
  OUT CHAR8        *Out,
  IN  UINTN        OutSize
  )
{
  UINTN  Length;
  UINTN  Keep;

  if ((Out == NULL) || (OutSize < 5)) {
    return;
  }

  Length = AsciiStrLen (Text);
  if (Length < OutSize) {
    AsciiSPrint (Out, OutSize, "%a", Text);
    return;
  }

  Keep = OutSize - 4;                   // room for "..."
  while ((Keep > 0) && (Text[Keep] != ' ') && (Text[Keep] != '\0')) {
    Keep--;
  }

  if (Keep == 0) {
    Keep = OutSize - 4;
  }

  CopyMem (Out, Text, Keep);
  CopyMem (&Out[Keep], "...", 4);
}

/**
  Read the driver's own refusal record after a failed StartHypervisor().

  The driver installs it on a handle of its own, pointing at runtime-pool
  memory, exactly because EDK II unloads the driver image when its entry point
  returns an error.  This function is therefore the one place that turns "the
  driver returned EFI_DEVICE_ERROR" into "the emulator KAT failed: 3 of 174
  checks, first was POPCNT32_EAX_EBX" on a board with no serial port.
**/
STATIC
VOID
DiagGatherDriverRefusal (
  VOID
  )
{
  VOID                   *Instance;
  CONST SSE42HV_REFUSAL  *Refusal;

  Instance         = NULL;
  mDiagRefusal     = NULL;
  mDiagRefusalSeen = FALSE;
  mDiagRefusalLine1[0] = '\0';
  mDiagRefusalLine2[0] = '\0';

  if (!EFI_ERROR (mDiagDriver.Status)) {
    return;                           // there was no refusal to explain
  }

  if (EFI_ERROR (gBS->LocateProtocol (&gSse42HvRefusalProtocolGuid, NULL, &Instance)) ||
      (Instance == NULL))
  {
    LogLine (
      "SSE42HV-BOOTMENU: diag refusal record absent - the driver published none "
      "(the status above is all there is)"
      );
    return;
  }

  Refusal = (CONST SSE42HV_REFUSAL *)Instance;
  if ((Refusal->Signature != SSE42HV_REFUSAL_SIGNATURE) ||
      (Refusal->Version != SSE42HV_REFUSAL_VERSION) ||
      (Refusal->StageName[0] == '\0'))
  {
    LogLine (
      "SSE42HV-BOOTMENU: diag refusal record rejected - signature=0x%x version=%u",
      Refusal->Signature,
      Refusal->Version
      );
    return;
  }

  mDiagRefusal     = Refusal;
  mDiagRefusalSeen = TRUE;

  AsciiSPrint (mDiagRefusalLine1, sizeof (mDiagRefusalLine1),
               "HYPERVISOR REFUSED: %a", Refusal->StageName);
  DiagFitText (Refusal->Detail, mDiagRefusalLine2, MENU_COLS - 3);

  LogLine (
    "SSE42HV-BOOTMENU: diag refusal stage=%a step=%d/%d failed=%d status=%r "
    "v0=0x%lx v1=0x%lx v2=0x%lx v3=0x%lx detail=%a",
    Refusal->StageName,
    (UINT32)Refusal->Step,
    (UINT32)Refusal->StepCount,
    (UINT32)Refusal->Failed,
    Refusal->Status,
    Refusal->Value0,
    Refusal->Value1,
    Refusal->Value2,
    Refusal->Value3,
    Refusal->Detail
    );
}

/**
  The short sentence the status block and the detail page's first line use.
  Falls back to the CPU/MSR cause when the driver published no record.
**/
STATIC
CONST CHAR8 *
DiagRefusalText (
  VOID
  )
{
  if (mDiagRefusalSeen) {
    return mDiagRefusal->StageName;
  }

  return mDiagCauseText;
}

/**
  Load \Sse42HvDxe.efi from the volume this application was loaded from (and,
  as a fallback, from any other volume) and let its entry point run.  The
  returned status is StartImage's: an error means the hypervisor refused to
  come up.

  v60 (first real-hardware boot): the returned status is now RECORDED in
  mDiagDriver and returned unchanged.  The application used to print a message
  and fall through to `return EFI_SUCCESS` after a failed entry point, so the
  menu came up with a bare `NOT ACTIVE` verdict and no reason - which is
  exactly what the board photographed.  The caller keeps the menu up and the
  diagnostic screen explains it; what must never happen is booting a guest
  silently under a hypervisor that is not there.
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

  mDiagDriver.Attempted = TRUE;
  mDiagDriver.Loaded    = FALSE;
  mDiagDriver.Status    = EFI_SUCCESS;
  AsciiSPrint (mDiagDriver.Stage, sizeof (mDiagDriver.Stage), "%a", "not-started");
  AsciiSPrint (mDiagDriver.Reason, sizeof (mDiagDriver.Reason), "%a",
               "the driver was not started");

  if (HypervisorActive ()) {
    LogLine ("SSE42HV-BOOTMENU: driver already active (protocol present) - not starting it twice");
    AsciiSPrint (mDiagDriver.Stage, sizeof (mDiagDriver.Stage), "%a", "already-active");
    AsciiSPrint (mDiagDriver.Reason, sizeof (mDiagDriver.Reason), "%a",
                 "the protocol was already installed by an earlier load");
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
        mDiagDriver.Status = Status;
        AsciiSPrint (mDiagDriver.Stage, sizeof (mDiagDriver.Stage), "%a", "load-image");
        AsciiSPrint (mDiagDriver.Reason, sizeof (mDiagDriver.Reason), "%a",
                     "LoadImage(\\Sse42HvDxe.efi) returned this status");
        continue;
      }

      Loaded             = 1;
      mDiagDriver.Loaded = TRUE;
      LogLine ("SSE42HV-BOOTMENU: driver image loaded - starting the entry point (KAT, VMXON, S3 policy)");
      Status = gBS->StartImage (Image, NULL, NULL);
      mDiagDriver.Status = Status;
      AsciiSPrint (mDiagDriver.Stage, sizeof (mDiagDriver.Stage), "%a", "start-image");

      if (EFI_ERROR (Status)) {
        LogLine ("SSE42HV-BOOTMENU: driver entry point FAILED: %r", Status);
        ScreenRowFormat (ROW_MESSAGE, "  DRIVER FAILED - entry point returned %r", Status);
        AsciiSPrint (
          mDiagDriver.Reason,
          sizeof (mDiagDriver.Reason),
          "%a",
          (Status == EFI_UNSUPPORTED)
          ? "the CPU gate refused before VMXON (its serial log names it)"
          : "the entry point returned this status (its serial log names the reason)"
          );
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
        mDiagDriver.Status = EFI_DEVICE_ERROR;
        AsciiSPrint (mDiagDriver.Stage, sizeof (mDiagDriver.Stage), "%a", "no-protocol");
        AsciiSPrint (mDiagDriver.Reason, sizeof (mDiagDriver.Reason), "%a",
                     "the entry point returned success but installed no protocol");
        return EFI_DEVICE_ERROR;
      }

      AsciiSPrint (mDiagDriver.Stage, sizeof (mDiagDriver.Stage), "%a", "active");
      AsciiSPrint (mDiagDriver.Reason, sizeof (mDiagDriver.Reason), "%a",
                   "the driver's entry point ran the KAT and installed its protocol");
      break;
    }

    if (OwnBuffer && (Handles != NULL)) {
      FreePool (Handles);
    }
  }

  if (Loaded == 0) {
    LogLine ("SSE42HV-BOOTMENU: Sse42HvDxe.efi not found on any volume - the menu stays up");
    PaintRow (ROW_MESSAGE, "  DRIVER MISSING - \\Sse42HvDxe.efi is not on any volume");
    mDiagDriver.Status = EFI_NOT_FOUND;
    AsciiSPrint (mDiagDriver.Stage, sizeof (mDiagDriver.Stage), "%a", "missing");
    AsciiSPrint (mDiagDriver.Reason, sizeof (mDiagDriver.Reason), "%a",
                 "\\Sse42HvDxe.efi is on no volume this firmware enumerated");
    return EFI_NOT_FOUND;
  }

  return Status;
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
PaintGfxMenu (
  VOID
  );

/**
  Open the graphics session and paint the one-screen menu.

  This replaces the old 2.5 s splash: the logo, the menu list, the status, the
  copyright and the Ko-fi URL are on ONE screen (the user's request), so there
  is no page to wait on and no key to "skip".  Without a GOP/VBE mode the
  80x25 console keeps the same words and the same footer line.
**/
STATIC
VOID
ShowSplash (
  VOID
  )
{
#ifdef SSE42HV_BOOTMENU_TEXT_ONLY
  //
  // TEST ONLY: force the 80x25 path so the text-fallback evidence (the alert
  // rows' attributes on 0xB8000) can be captured on a machine whose firmware
  // would otherwise provide a VBE mode.  Never defined in a shipped build.
  //
  LogLine ("SSE42HV-BOOTMENU: text-only test build - graphics menu not attempted");
  return;
#endif

  if (!Sse42HvBootGfxBegin ()) {
    LogLine ("SSE42HV-BOOTMENU: gfx menu skipped - no GOP/VBE graphics mode, text console kept");
    PaintProgress ("starting", 0, 0);
    return;
  }

  LogLine (
    "SSE42HV-BOOTMENU: gfx menu begin mode=%a logo=%a",
    Sse42HvBootGfxModeName (),
    Sse42HvBootGfxLogoReady () ? "jpeg" : "absent"
    );
  //
  // NOT the menu: the entry list does not exist yet.  Painting the finished
  // page here is what put an empty, selectable-looking table on the board for
  // the whole (slow) enumeration; the page now says it is scanning.
  //
  PaintProgress ("starting", 0, 0);
  LogLine ("SSE42HV-BOOTMENU: gfx menu end - scanning page painted");
}


//
// Graphical page scratch: thirteen rows of four columns (index, label, size,
// boot target), plus the status and header lines.  Static, because the boot
// manager has no heap of its own and the page is repainted from the same
// buffers.
//
STATIC CHAR8  mGfxColumn[MENU_TABLE_ROWS][4][72];
STATIC CHAR8  mGfxStatus[96];
STATIC CHAR8  mGfxMessage[96];
STATIC CHAR8  mGfxLineHypervisor[96];
STATIC CHAR8  mGfxLineCpus[80];
STATIC CHAR8  mGfxLineS3[96];
//
// The bypass banner is two lines because the sentence the user asked for does
// not fit one row: the file, how it was detected, the consequence, the repair.
// They are only non-empty while a bypassed chain is enumerated.
//
STATIC CHAR8  mGfxBypass1[128];
STATIC CHAR8  mGfxBypass2[128];

//
// Palette of the graphical page (0x00RRGGBB).  Black background, as the user's
// reference screen.  The key/hint colours are the requested set, chosen so
// RGB565 quantisation cannot shift them perceptibly (the expanded values are
// noted where they differ): #0000A0 -> #0000A2, #A0A0A0 -> #A2A2A2,
// #FFE87C -> #FFEB7B, #FFA64D -> #FFA64A.
//
#define GFX_MENU_BG        0x000000u
#define GFX_MENU_TITLE     0xFFFFFFu
#define GFX_MENU_TEXT      0xC8D0E0u
#define GFX_MENU_DIM       0x8A93A6u
#define GFX_MENU_URL       0x5BD1E6u
#define GFX_MENU_ACCENT    0xE23A5Au
#define GFX_MENU_SELECT    0x1E3A5Fu
#define GFX_MENU_MARK      0xE8C060u
//
// Key hints: the bracketed key words are white on blue; everything around them
// is the hint grey on the page background.  The pairs are per-run data passed
// to Sse42HvBootGfxDrawTextRuns - there is no global text colour here.
//
#define GFX_MENU_KEY_FG    0xFFFFFFu
#define GFX_MENU_KEY_BG    0x0000A0u
#define GFX_MENU_HINT_FG   0xA0A0A0u
//
// Two-line footer: copyright in light yellow, the support appeal in light
// orange.  Both are centred independently on the mode width.
//
#define GFX_MENU_COPYRIGHT 0xFFE87Cu
#define GFX_MENU_SUPPORT   0xFFA64Du

//
// The supported-keys line, as styled runs.  The bracketed runs are the key
// names; the separating text stays outside the blue.  One array, drawn by the
// general run primitive, so the same words and the same colours are used by
// the graphics page and (as VGA attributes) by the text fallback.
//
// v60: `[D] Diag` is the read-only diagnostics page.  D does not collide with
// any existing key (S support, A install, C config, R/Esc rescan, Enter boot).
// `[U] USB` is the one-way native-USB claim; it was previously reachable only
// by knowing the key.  The `+/-` and Esc synonyms still work but are not named
// on this line: the line must stay inside the 800x600 text column, so the
// space came from the two synonyms.
//
// The native-USB claim is `[U]`.  It used to be reachable but not named
// anywhere on the page, so the one action that changes who owns the USB
// controllers was undiscoverable; it is in this line now.  Four characters are
// given back by dropping the `/+/-` aliases from the select hint (the keys
// still work, they are just no longer advertised).
//
STATIC CONST SSE42HV_BOOT_TEXT_RUN  mGfxKeysRuns[] = {
  { "[Up/Down]",     GFX_MENU_KEY_FG, GFX_MENU_KEY_BG },
  { ": Select  ",    GFX_MENU_HINT_FG, GFX_MENU_BG    },
  { "[Enter]",       GFX_MENU_KEY_FG, GFX_MENU_KEY_BG },
  { " Boot  ",       GFX_MENU_HINT_FG, GFX_MENU_BG    },
  { "[S]",           GFX_MENU_KEY_FG, GFX_MENU_KEY_BG },
  { " Support  ",    GFX_MENU_HINT_FG, GFX_MENU_BG    },
  { "[A]",           GFX_MENU_KEY_FG, GFX_MENU_KEY_BG },
  { " Install  ",    GFX_MENU_HINT_FG, GFX_MENU_BG    },
  { "[C]",           GFX_MENU_KEY_FG, GFX_MENU_KEY_BG },
  { " Config  ",     GFX_MENU_HINT_FG, GFX_MENU_BG    },
  { "[D]",           GFX_MENU_KEY_FG, GFX_MENU_KEY_BG },
  { " Diag  ",       GFX_MENU_HINT_FG, GFX_MENU_BG    },
  { "[U]",           GFX_MENU_KEY_FG, GFX_MENU_KEY_BG },
  { " USB  ",        GFX_MENU_HINT_FG, GFX_MENU_BG    },
  { "[R]",           GFX_MENU_KEY_FG, GFX_MENU_KEY_BG },
  { " Re-walk",      GFX_MENU_HINT_FG, GFX_MENU_BG    }
};

//
// The same keys as text-mode runs: the 80x25 path has one attribute byte per
// cell, so it can express the exact same white-on-blue / grey-on-black split.
//
// There are TWO rows here, not one.  The single row this replaces was 82
// characters for a 79-column screen (measured in the 80x25 capture: it ended
// `[R/Esc] Res`), and adding `[D] Diag` would have cut two more words.  The
// text page gives up one table row for the second key row; the graphics page
// keeps its single measured line.  `[U] USB` is on the second text row and its
// length was checked against the 79-column model (the row is 61 characters).
//
STATIC CONST MENU_TEXT_RUN  mTextKeysRuns[] = {
  { "  ",             MENU_TEXT_ATTR   },
  { "[Up/Down]",      MENU_KEY_ATTR    },
  { " Select  ",      MENU_TEXT_ATTR   },
  { "[Enter]",        MENU_KEY_ATTR    },
  { " Boot  ",        MENU_TEXT_ATTR   },
  { "[S]",            MENU_KEY_ATTR    },
  { " Support",       MENU_TEXT_ATTR   }
};

STATIC CONST MENU_TEXT_RUN  mTextKeysRuns2[] = {
  { "  ",             MENU_TEXT_ATTR   },
  { "[A]",            MENU_KEY_ATTR    },
  { " Install  ",     MENU_TEXT_ATTR   },
  { "[C]",            MENU_KEY_ATTR    },
  { " Config  ",      MENU_TEXT_ATTR   },
  { "[D]",            MENU_KEY_ATTR    },
  { " Diag  ",        MENU_TEXT_ATTR   },
  { "[U]",            MENU_KEY_ATTR    },
  { " USB  ",         MENU_TEXT_ATTR   },
  { "[R/Esc]",        MENU_KEY_ATTR    },
  { " Re-walk",       MENU_TEXT_ATTR   }
};

/**
  Rebuild the strings of the graphical page from the current state.  One place,
  so a repaint after a key and a repaint after a failed boot say the same thing.
**/
STATIC
VOID
FormatGfxMenu (
  VOID
  )
{
  UINTN  Row;
  UINTN  Index;

  if (HypervisorActive ()) {
    AsciiSPrint (mGfxLineHypervisor, sizeof (mGfxLineHypervisor),
                 "hypervisor: ACTIVE - KAT passed, VMXON done, S3 policy applied");
  } else {
    //
    // v60: the bare verdict is replaced by the cause DiagBuildVerdict() found,
    // which is what turns `NOT ACTIVE` into something the operator can act on.
    //
    AsciiSPrint (mGfxLineHypervisor, sizeof (mGfxLineHypervisor), "%a", mDiagBannerGfx);
  }

  AsciiSPrint (mGfxLineCpus, sizeof (mGfxLineCpus),
               "CPUs: %d logical (ACPI MADT)", (UINT32)mEnabledCpus);

  if (mS3Armed) {
    AsciiSPrint (mGfxLineS3, sizeof (mGfxLineS3),
                 "S3: armed (ACPI rev %d, \\_S3 in the DSDT)", (UINT32)mAcpiRevision);
  } else {
    AsciiSPrint (mGfxLineS3, sizeof (mGfxLineS3),
                 "S3: refused or absent (ACPI rev %d)", (UINT32)mAcpiRevision);
  }

  if (mSelected < mFirstVisible) {
    mFirstVisible = mSelected;
  }

  if ((mEntryCount > 0) && (mSelected >= mFirstVisible + MENU_TABLE_ROWS)) {
    mFirstVisible = mSelected - MENU_TABLE_ROWS + 1;
  }

  for (Row = 0; Row < MENU_TABLE_ROWS; Row++) {
    Index = mFirstVisible + Row;
    mGfxColumn[Row][0][0] = '\0';
    mGfxColumn[Row][1][0] = '\0';
    mGfxColumn[Row][2][0] = '\0';
    mGfxColumn[Row][3][0] = '\0';
    if (Index >= mEntryCount) {
      continue;
    }

    //
    // A bypassed entry is marked with `!` in the index column and drawn in the
    // warning colour below, so the row that must not be booted is not mistaken
    // for an ordinary one.  The two-line banner above the keys says why.
    //
    AsciiSPrint (mGfxColumn[Row][0], sizeof (mGfxColumn[Row][0]), "%a %d",
                 mEntryBypassed[Index] ? "!" : ((Index == mSelected) ? ">" : " "),
                 (UINT32)(Index + 1));
    AsciiSPrint (mGfxColumn[Row][1], sizeof (mGfxColumn[Row][1]), "%s",
                 mEntries[Index].Volume);
    AsciiSPrint (mGfxColumn[Row][2], sizeof (mGfxColumn[Row][2]), "%dM",
                 (UINT32)(mEntries[Index].VolumeBytes >> 20));
    AsciiSPrint (mGfxColumn[Row][3], sizeof (mGfxColumn[Row][3]), "%s (%s)",
                 mEntries[Index].Path, mEntries[Index].What);
  }

  if (mBypassCount != 0) {
    AsciiSPrint (
      mGfxBypass1,
      sizeof (mGfxBypass1),
      "HYPERVISOR BYPASSED: \\EFI\\BOOT\\BOOTX64.EFI was replaced (size/digest mismatch)"
      );
    AsciiSPrint (
      mGfxBypass2,
      sizeof (mGfxBypass2),
      "this disk will boot without the hypervisor - [A] then [I] repairs it"
      );
  } else {
    mGfxBypass1[0] = '\0';
    mGfxBypass2[0] = '\0';
  }

  if (mEnumerating) {
    //
    // The page is on screen BEFORE the first volume exists, so it must say what
    // it is doing.  The board showed a finished-looking menu with an empty table
    // for the whole (slow) enumeration and then timed it out; a page that names
    // the work and counts what it has found cannot be read as "nothing there".
    //
    AsciiSPrint (
      mGfxStatus,
      sizeof (mGfxStatus),
      "Scanning boot media (%a): %d volume(s), %d entry(ies) - please wait",
      (mProgressWhat[0] != '\0') ? mProgressWhat : "working",
      (UINT32) mProgressVolumes,
      (UINT32) mProgressEntries
      );
  } else if (mEntryCount == 0) {
    AsciiSPrint (mGfxStatus, sizeof (mGfxStatus), "%a", DiagEmptyStatus ());
  } else if (!HypervisorActive ()) {
    if (VtxOfferAvailable ()) {
      AsciiSPrint (mGfxStatus, sizeof (mGfxStatus),
                   "virtualization locked off - [V] for the one-bit NVRAM change");
    } else if (mVtxReport[0] != 0) {
      AsciiSPrint (mGfxStatus, sizeof (mGfxStatus), "%a", mVtxReport);
    } else if (mGateOverrideArmed) {
      AsciiSPrint (mGfxStatus, sizeof (mGfxStatus),
                   "OVERRIDE ARMED: [Y] boots entry %d natively - no SSE4.2/POPCNT/XSAVE",
                   (UINT32)(mSelected + 1));
    } else {
      AsciiSPrint (mGfxStatus, sizeof (mGfxStatus),
                   "HYPERVISOR REFUSED - [O] to override, [D] for the facts");
    }
  } else if ((mBypassCount != 0) && (AutoBootEntry () == MENU_MAX_ENTRIES)) {
    AsciiSPrint (mGfxStatus, sizeof (mGfxStatus),
                 "Every entry is bypassed - press Enter to boot one anyway");
  } else if (mConfigTimeout == 0) {
    AsciiSPrint (mGfxStatus, sizeof (mGfxStatus),
                 "Select entry %d of %d and press Enter (timeout 0 = wait for a key)",
                 (UINT32)(mSelected + 1), (UINT32)mEntryCount);
  } else if (mCountdown > 0) {
    AsciiSPrint (mGfxStatus, sizeof (mGfxStatus),
                 "Booting entry %d of %d in %d s (any key cancels)",
                 (UINT32)(mSelected + 1), (UINT32)mEntryCount, (UINT32)mCountdown);
  } else {
    AsciiSPrint (mGfxStatus, sizeof (mGfxStatus),
                 "Selected entry %d of %d - press Enter to boot",
                 (UINT32)(mSelected + 1), (UINT32)mEntryCount);
  }
}

/**
  Record the last message and show it on whichever console is active.
**/
STATIC
VOID
SetMessage (
  IN CONST CHAR8  *Format,
  ...
  )
{
  VA_LIST  Marker;

  VA_START (Marker, Format);
  AsciiVSPrint (mGfxMessage, sizeof (mGfxMessage), Format, Marker);
  VA_END (Marker);

  //
  // While a bypassed chain is enumerated or the driver's refusal is up, row 6
  // is an alert row and a transient message must not erase it: the warning
  // stays on screen and the message is still in the COM1 stream through the
  // caller's LogLine().
  //
  if ((mBypassCount == 0) && !mDiagRefusalSeen) {
    ScreenRowFormat (ROW_MESSAGE, "  %a", mGfxMessage);
  }

  if (Sse42HvBootGfxActive ()) {
    PaintGfxMenu ();
  }
}

/**
  Body and title scales, derived from the real mode height and the parsed cell
  height (never a hard-coded face size).  The page and the status repaint share
  these, so a countdown tick cannot draw at a different size than the page.

  With the Helvetica cells (21 px body, 35 px title) the formula yields 0.83 at
  1024x768 and 0.66 at 800x600; the floor only bites on a 640x480 panel.  The
  previous floor of 1.0 existed for the 10-px ISO cell and would have rendered
  the new body at its native 21 px, too wide for the table at 800x600.
**/
STATIC
UINT32
BootMenuBodyScale (
  VOID
  )
{
  UINT32  Height;
  UINT32  Cell;
  UINT32  Scale;

  if (!Sse42HvBootGfxActive ()) {
    return SSE42HV_BOOT_SCALE_ONE;
  }

  Height = Sse42HvBootGfxHeight ();
  Cell   = Sse42HvBootGfxFaceHeight (SSE42HV_BOOT_FACE_BODY);
  if ((Height == 0) || (Cell == 0)) {
    return SSE42HV_BOOT_SCALE_MIN;
  }

  Scale = (UINT32)(((UINT64)Height << 16) / 44u / Cell);
  if (Scale < SSE42HV_BOOT_SCALE_MIN) {
    Scale = SSE42HV_BOOT_SCALE_MIN;
  }
  return Scale;
}

STATIC
UINT32
BootMenuTitleScale (
  VOID
  )
{
  UINT32  Height;
  UINT32  Cell;
  UINT32  Scale;

  if (!Sse42HvBootGfxActive ()) {
    return SSE42HV_BOOT_SCALE_ONE;
  }

  Height = Sse42HvBootGfxHeight ();
  Cell   = Sse42HvBootGfxFaceHeight (SSE42HV_BOOT_FACE_TITLE);
  if ((Height == 0) || (Cell == 0)) {
    return SSE42HV_BOOT_SCALE_MIN;
  }

  Scale = (UINT32)(((UINT64)Height << 16) / 26u / Cell);
  if (Scale < SSE42HV_BOOT_SCALE_MIN) {
    Scale = SSE42HV_BOOT_SCALE_MIN;
  }
  return Scale;
}

/**
  Copy Text into Out, shortened with a trailing "..." only when it does not fit
  MaxWidth.  Returns the width of what was written (0 when even "..." does not
  fit).  This is the last resort for a pathologically long label; the normal
  layout sizes the columns so that every realistic label fits untouched.
**/
STATIC
UINT32
BootMenuFitText (
  IN  UINTN        Face,
  IN  UINT32       Scale,
  IN  CONST CHAR8  *Text,
  IN  UINT32       MaxWidth,
  OUT CHAR8        *Out,
  IN  UINTN        OutSize
  )
{
  UINTN   Length;
  UINTN   Keep;
  UINTN   Index;
  UINT32  Width;

  if ((Out == NULL) || (OutSize < 2u) || (Text == NULL)) {
    return 0;
  }

  Length = 0;
  while ((Text[Length] != '\0') && ((Length + 1u) < OutSize)) {
    Out[Length] = Text[Length];
    Length++;
  }
  Out[Length] = '\0';

  Width = Sse42HvBootGfxTextWidth (Face, Scale, Out);
  if (Width <= MaxWidth) {
    return Width;
  }

  //
  // Drop one character at a time and re-measure with "..." appended.  The
  // strings here are at most a couple of dozen characters, so the quadratic
  // scan costs nothing at boot.
  //
  for (Keep = Length; Keep > 0; Keep--) {
    if ((Keep + 4u) > OutSize) {
      continue;
    }
    for (Index = 0; Index < Keep; Index++) {
      Out[Index] = Text[Index];
    }
    Out[Keep]      = '.';
    Out[Keep + 1u] = '.';
    Out[Keep + 2u] = '.';
    Out[Keep + 3u] = '\0';
    Width = Sse42HvBootGfxTextWidth (Face, Scale, Out);
    if (Width <= MaxWidth) {
      return Width;
    }
  }

  Out[0] = '\0';
  return 0;
}

/**
  Paint the one-screen graphics page: logo, identity, the menu list, the
  status and the copyright + Ko-fi footer, all visible together.

  Every size is derived from the real mode dimensions, so the same code lays
  out 1024x768 and 800x600 (the two modes the captures use).
**/
STATIC
VOID
PaintGfxMenu (
  VOID
  )
{
  UINT32      Width;
  UINT32      Height;
  UINT32      Margin;
  UINT32      LogoSize;
  UINT32      TextX;
  UINT32      TextW;
  UINT32      BodyScale;
  UINT32      TitleScale;
  UINT32      BodyLine;
  UINT32      TitleLine;
  UINT32      Y;
  UINT32      FooterY;
  UINT32      CopyrightY;
  UINT32      StatusY;
  UINT32      KeysY;
  UINT32      RowTop;
  UINT32      RowLine;
  UINTN       Rows;
  UINTN       Row;
  UINTN       Index;
  CHAR8       VersionLine[96];
  UINT32      X;

  if (!Sse42HvBootGfxActive ()) {
    return;
  }

  Width  = Sse42HvBootGfxWidth ();
  Height = Sse42HvBootGfxHeight ();
  Margin = Width / 32u;
  if (Margin < 12u) {
    Margin = 12u;
  }

  //
  // Body/title scales come from the shared helpers (mode height and the parsed
  // cell height), so the status repaint uses exactly the same numbers.
  //
  BodyScale  = BootMenuBodyScale ();
  TitleScale = BootMenuTitleScale ();

  BodyLine  = Sse42HvBootGfxLineHeight (SSE42HV_BOOT_FACE_BODY, BodyScale);
  TitleLine = Sse42HvBootGfxLineHeight (SSE42HV_BOOT_FACE_TITLE, TitleScale);

  FormatGfxMenu ();

  Sse42HvBootGfxClear (GFX_MENU_BG);

  //
  // Left column: the logo, as large as the page allows.
  //
  LogoSize = Height / 3u;
  if (LogoSize > Width / 4u) {
    LogoSize = Width / 4u;
  }
  if (LogoSize > 256u) {
    LogoSize = 256u;
  }
  if (LogoSize < 128u) {
    LogoSize = 0;
  }

  if (LogoSize != 0) {
    Sse42HvBootGfxDrawLogo (Margin, Margin, LogoSize);
  }

  TextX = (LogoSize != 0) ? (Margin + LogoSize + Margin) : Margin;
  TextW = Width - TextX - Margin;

  //
  // Title block.
  //
  Y = Margin;
  (VOID)Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_TITLE, TitleScale,
                                TextX, Y, "Sse42Hv Boot Manager", GFX_MENU_TITLE);
  Y += TitleLine + 6u;

  (VOID)Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_BODY, BodyScale, TextX, Y,
                                SSE42HV_BOOT_SPLASH_SUMMARY1, GFX_MENU_TEXT);
  Y += BodyLine;
  (VOID)Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_BODY, BodyScale, TextX, Y,
                                SSE42HV_BOOT_SPLASH_SUMMARY2, GFX_MENU_TEXT);
  Y += BodyLine + 4u;

  AsciiSPrint (VersionLine, sizeof (VersionLine), "Version %a", SSE42HV_VERSION_STRING);
  (VOID)Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_BODY, BodyScale, TextX, Y,
                                VersionLine, GFX_MENU_DIM);
  Y += BodyLine + 8u;

  Sse42HvBootGfxFill (TextX, Y, TextW, 2u, GFX_MENU_ACCENT);
  Y += 10u;

  (VOID)Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_BODY, BodyScale, TextX, Y,
                                mGfxLineHypervisor, GFX_MENU_TEXT);
  Y += BodyLine;
  (VOID)Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_BODY, BodyScale, TextX, Y,
                                mGfxLineCpus, GFX_MENU_TEXT);
  Y += BodyLine;
  (VOID)Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_BODY, BodyScale, TextX, Y,
                                mGfxLineS3, GFX_MENU_TEXT);
  Y += BodyLine + 12u;

  //
  // Footer block, from the bottom up: the support appeal (light orange), the
  // copyright (light yellow), the accent rule, the status line and the keys
  // line.  Both footer lines are centred independently, each from its own
  // measured width, because they are different lengths.
  //
  FooterY     = Height - Margin - BodyLine;          // support appeal
  CopyrightY  = FooterY - BodyLine;                  // copyright
  StatusY     = CopyrightY - BodyLine - 6u;          // countdown / status
  KeysY       = StatusY - BodyLine - 6u;             // supported keys

  {
    UINT32  CopyrightWidth;
    UINT32  SupportWidth;

    CopyrightWidth = Sse42HvBootGfxTextWidth (SSE42HV_BOOT_FACE_BODY, BodyScale,
                                              SSE42HV_COPYRIGHT_LINE);
    SupportWidth   = Sse42HvBootGfxTextWidth (SSE42HV_BOOT_FACE_BODY, BodyScale,
                                              SSE42HV_BOOT_SUPPORT_APPEAL);

    (VOID)Sse42HvBootGfxDrawText (
             SSE42HV_BOOT_FACE_BODY, BodyScale,
             (Width - SupportWidth) / 2u,
             FooterY, SSE42HV_BOOT_SUPPORT_APPEAL, GFX_MENU_SUPPORT);

    (VOID)Sse42HvBootGfxDrawText (
             SSE42HV_BOOT_FACE_BODY, BodyScale,
             (Width - CopyrightWidth) / 2u,
             CopyrightY, SSE42HV_COPYRIGHT_LINE, GFX_MENU_COPYRIGHT);

    //
    // Both centring positions are measured, not estimated, and are stated in
    // the capture's own log so the screenshot can be checked against them.
    //
    LogLine (
      "SSE42HV-BOOTMENU: footer copyright width=%d px centred x=%d, support width=%d px centred x=%d, mode=%dx%d",
      CopyrightWidth, (Width - CopyrightWidth) / 2u,
      SupportWidth, (Width - SupportWidth) / 2u,
      Width, Height
      );
  }

  Sse42HvBootGfxFill (Margin, CopyrightY - 8u, Width - 2u * Margin, 1u, 0x24304Au);

  //
  // The status line (the countdown, or the selection/no-media text) is centred
  // on the mode width from its own measured width, and repainted the same way
  // by PaintGfxStatus().
  //
  {
    UINT32  StatusWidth;
    UINT32  StatusX;

    StatusWidth = Sse42HvBootGfxTextWidth (SSE42HV_BOOT_FACE_BODY, BodyScale,
                                           mGfxStatus);
    if (StatusWidth >= Width) {
      StatusWidth = Width;
    }
    StatusX = (Width - StatusWidth) / 2u;

    (VOID)Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_BODY, BodyScale,
                                  StatusX, StatusY, mGfxStatus, GFX_MENU_MARK);

    LogLine (
      "SSE42HV-BOOTMENU: status line '%a' width=%d px centred x=%d of %d",
      mGfxStatus, StatusWidth, StatusX, Width
      );
  }

  if (mDiagRefusalSeen) {
    UINT32  BandY;
    UINT32  BandHeight;

    //
    // The driver-refusal band (v60): the same red strip the text fallback puts
    // on rows 2 and 6, with the same two lines.  It wins the band over the
    // bypass banner because it is the sentence that explains NOT ACTIVE.
    //
    BandHeight = 2u * BodyLine + 8u;
    BandY      = (KeysY > BandHeight + 8u) ? (KeysY - BandHeight - 8u) : 0u;
    Sse42HvBootGfxFill (Margin, BandY, Width - 2u * Margin, BandHeight, 0x8B1A1A);
    (VOID)Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_BODY, BodyScale,
                                  Margin + 6u, BandY + 3u,
                                  mDiagRefusalLine1, 0xFFFFFF);
    (VOID)Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_BODY, BodyScale,
                                  Margin + 6u, BandY + 3u + BodyLine,
                                  mDiagRefusalLine2, 0xFFFFFF);
    LogLine (
      "SSE42HV-BOOTMENU: refusal banner drawn bandY=%d height=%d stage=%a",
      BandY, BandHeight, mDiagRefusal->StageName
      );
  } else if (mBypassCount != 0) {
    UINT32  BandY;
    UINT32  BandHeight;

    //
    // The bypass band: a red strip with the two white lines the text fallback
    // puts on rows 2 and 6.  It sits above the keys line, and the table's row
    // budget below is reduced by its height so it can never be painted over.
    //
    BandHeight = 2u * BodyLine + 8u;
    BandY      = (KeysY > BandHeight + 8u) ? (KeysY - BandHeight - 8u) : 0u;
    Sse42HvBootGfxFill (Margin, BandY, Width - 2u * Margin, BandHeight, 0x8B1A1A);
    (VOID)Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_BODY, BodyScale,
                                  Margin + 6u, BandY + 3u,
                                  mGfxBypass1, 0xFFFFFF);
    (VOID)Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_BODY, BodyScale,
                                  Margin + 6u, BandY + 3u + BodyLine,
                                  mGfxBypass2, 0xFFFFFF);
    LogLine (
      "SSE42HV-BOOTMENU: bypass banner drawn bandY=%d height=%d",
      BandY, BandHeight
      );
  }

  if (mGfxMessage[0] != '\0') {
    (VOID)Sse42HvBootGfxDrawText (
             SSE42HV_BOOT_FACE_BODY, BodyScale, Margin,
             ((mBypassCount != 0) || mDiagRefusalSeen)
               ? (KeysY - 3u * BodyLine - 20u)
               : (KeysY - BodyLine - 6u),
             mGfxMessage, GFX_MENU_ACCENT
             );
  }

  //
  // Supported keys as one line of styled runs: the bracketed key names are
  // white on blue, the words around them are the hint grey on the page
  // background.  Drawn by the general run primitive from mGfxKeysRuns, so the
  // page owns the colours and the primitive knows nothing about keys.
  //
  {
    UINT32  KeyWidth;

    KeyWidth = Sse42HvBootGfxTextRunsWidth (SSE42HV_BOOT_FACE_BODY, BodyScale,
                                            mGfxKeysRuns,
                                            ARRAY_SIZE (mGfxKeysRuns));
    (VOID)Sse42HvBootGfxDrawTextRuns (SSE42HV_BOOT_FACE_BODY, BodyScale,
                                      TextX, KeysY,
                                      mGfxKeysRuns, ARRAY_SIZE (mGfxKeysRuns));

    //
    // Measured proof for the capture: the run line must stay inside the text
    // column at both modes, and it does because the widths come from the same
    // renderer that draws it.
    //
    LogLine (
      "SSE42HV-BOOTMENU: key hints runs=%d width=%d px of %d px at body scale %d/65536, keys white 0x%06x on blue 0x%06x, hints 0x%06x on 0x%06x",
      (UINT32)ARRAY_SIZE (mGfxKeysRuns), KeyWidth, TextW, BodyScale,
      (UINT32)GFX_MENU_KEY_FG, (UINT32)GFX_MENU_KEY_BG,
      (UINT32)GFX_MENU_HINT_FG, (UINT32)GFX_MENU_BG
      );
  }

  //
  // The table: `#`, volume, size + boot target.  Only the rows that fit between
  // the header block and the keys line are drawn.
  //
  RowTop  = Y;
  RowLine = BodyLine + 3u;
  Rows    = MENU_TABLE_ROWS;
  {
    UINT32  Available;

    //
    // Everything the table must stay above: the keys line, the status line and
    // the two footer lines, with the same gaps the page leaves between them.
    // A bypassed chain reserves the two-line alert band as well, so the table
    // can never paint over the one message that must stay readable.
    //
    Available = (KeysY > 12u) ? (KeysY - 12u) : 0u;
    if ((mBypassCount != 0) || mDiagRefusalSeen) {
      UINT32  BandHeight;

      BandHeight = 2u * BodyLine + 16u;
      Available  = (Available > BandHeight) ? (Available - BandHeight) : 0u;
    }

    if (Available > RowTop) {
      Available -= RowTop;
    } else {
      Available = 0;
    }

    if ((RowLine != 0) && ((Available / RowLine) < Rows)) {
      Rows = Available / RowLine;
    }
  }

  //
  // The table: index, volume label, size, boot target.  Every column position
  // is MEASURED with Sse42HvBootGfxTextWidth() from the strings this page will
  // draw, never a fixed fraction of the panel.
  //
  // What the old layout did (and the captures showed): the label was drawn at
  // X + (BodyLine + 6) and the size + target at X + TextW/5.  At 1024x768 the
  // label column was 110 px for a 154 px "PAYLOAD hd2p1", and the "> 1" of the
  // index column is 26 px wide against a 24 px offset - so the index painted
  // over the label's first character and the label's tail was overwritten by
  // the size.  Measuring the four columns makes both impossible: each column
  // starts after the previous one's widest string plus a gap.
  //
  X = TextX;
  {
    UINT32  HashWidth;
    UINT32  LabelWidth;
    UINT32  SizeWidth;
    UINT32  TargetWidth;
    UINT32  Gap;
    UINT32  VolX;
    UINT32  SizeX;
    UINT32  TargetX;
    UINT32  TargetMax;
    UINT32  LabelMax;
    UINT32  MinTarget;
    UINT32  CellWidth;
    CHAR8   Cell[72];

    Gap = BodyLine / 2u;
    if (Gap < 6u) {
      Gap = 6u;
    }

    HashWidth   = Sse42HvBootGfxTextWidth (SSE42HV_BOOT_FACE_BODY, BodyScale, "> 32");
    LabelWidth  = Sse42HvBootGfxTextWidth (SSE42HV_BOOT_FACE_BODY, BodyScale, "volume");
    SizeWidth   = Sse42HvBootGfxTextWidth (SSE42HV_BOOT_FACE_BODY, BodyScale, "size");
    TargetWidth = 0;

    for (Row = 0; (Row < Rows) && (Row < MENU_TABLE_ROWS); Row++) {
      if (mGfxColumn[Row][1][0] == '\0') {
        continue;
      }
      CellWidth = Sse42HvBootGfxTextWidth (SSE42HV_BOOT_FACE_BODY, BodyScale,
                                           mGfxColumn[Row][0]);
      if (CellWidth > HashWidth) {
        HashWidth = CellWidth;
      }
      CellWidth = Sse42HvBootGfxTextWidth (SSE42HV_BOOT_FACE_BODY, BodyScale,
                                           mGfxColumn[Row][1]);
      if (CellWidth > LabelWidth) {
        LabelWidth = CellWidth;
      }
      CellWidth = Sse42HvBootGfxTextWidth (SSE42HV_BOOT_FACE_BODY, BodyScale,
                                           mGfxColumn[Row][2]);
      if (CellWidth > SizeWidth) {
        SizeWidth = CellWidth;
      }
      CellWidth = Sse42HvBootGfxTextWidth (SSE42HV_BOOT_FACE_BODY, BodyScale,
                                           mGfxColumn[Row][3]);
      if (CellWidth > TargetWidth) {
        TargetWidth = CellWidth;
      }
    }

    VolX    = X + HashWidth + Gap;
    SizeX   = VolX + LabelWidth + Gap;
    TargetX = SizeX + SizeWidth + Gap;

    //
    // The boot target is the one column that can be elided without losing the
    // entry's identity.  It keeps at least a quarter of the text column; if
    // the measured label column would push it further right, the label column
    // gives way (and only then is a label shortened with "...").
    //
    MinTarget = TextW / 4u;
    if (TargetX + MinTarget > X + TextW) {
      UINT32  Over;

      Over       = TargetX + MinTarget - (X + TextW);
      LabelWidth = (Over < LabelWidth) ? (LabelWidth - Over) : 0;
      SizeX      = VolX + LabelWidth + Gap;
      TargetX    = SizeX + SizeWidth + Gap;
    }

    LabelMax  = (SizeX > Gap + VolX) ? (SizeX - Gap - VolX) : 0;
    TargetMax = (X + TextW > TargetX) ? ((X + TextW) - TargetX) : 0;

    (VOID)Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_BODY, BodyScale, X, Y,
                                  "#", GFX_MENU_DIM);
    (VOID)Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_BODY, BodyScale, VolX, Y,
                                  "volume", GFX_MENU_DIM);
    (VOID)Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_BODY, BodyScale, SizeX, Y,
                                  "size", GFX_MENU_DIM);
    if (BootMenuFitText (SSE42HV_BOOT_FACE_BODY, BodyScale, "boot target",
                         TargetMax, Cell, sizeof (Cell)) != 0) {
      (VOID)Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_BODY, BodyScale, TargetX, Y,
                                    Cell, GFX_MENU_DIM);
    }
    Y += BodyLine + 2u;

    for (Row = 0; Row < Rows; Row++) {
      Index = mFirstVisible + Row;
      if (Index >= mEntryCount) {
        break;
      }

      if (Index == mSelected) {
        Sse42HvBootGfxFill (TextX - 4u, Y - 1u, TextW + 8u, RowLine + 1u, GFX_MENU_SELECT);
      }

      //
      // A bypassed entry keeps the blue selection band when it is selected, but
      // its text is the alert white; unselected, the whole row is the warning
      // red.  `!` in the index column is the shape-only cue (no colour needed).
      //
      if (mEntryBypassed[Index] && (Index != mSelected)) {
        Sse42HvBootGfxFill (TextX - 4u, Y - 1u, TextW + 8u, RowLine + 1u, 0x3A0E0Eu);
      }

      (VOID)Sse42HvBootGfxDrawText (
               SSE42HV_BOOT_FACE_BODY, BodyScale, X, Y,
               mGfxColumn[Row][0],
               (Index == mSelected)
               ? (mEntryBypassed[Index] ? 0xFFB0B0u : GFX_MENU_MARK)
               : (mEntryBypassed[Index] ? 0xFF6060u : GFX_MENU_TEXT)
               );

      (VOID)BootMenuFitText (SSE42HV_BOOT_FACE_BODY, BodyScale,
                             mGfxColumn[Row][1], LabelMax, Cell, sizeof (Cell));
      (VOID)Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_BODY, BodyScale, VolX, Y,
                                    Cell,
                                    mEntryBypassed[Index] ? 0xFFB0B0u : GFX_MENU_TEXT);

      (VOID)Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_BODY, BodyScale, SizeX, Y,
                                    mGfxColumn[Row][2],
                                    mEntryBypassed[Index] ? 0xFFB0B0u : GFX_MENU_TEXT);

      if (TargetMax != 0) {
        (VOID)BootMenuFitText (SSE42HV_BOOT_FACE_BODY, BodyScale,
                               mGfxColumn[Row][3], TargetMax, Cell, sizeof (Cell));
        if (Cell[0] != '\0') {
          (VOID)Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_BODY, BodyScale,
                                        TargetX, Y, Cell,
                                        mEntryBypassed[Index] ? 0xFFB0B0u : GFX_MENU_TEXT);
        }
      }

      Y += RowLine;
    }

    //
    // The measured geometry, once per boot with entries on the page: this is
    // the evidence that every column starts after the previous one and that
    // the label/hdNpM/size fit, at the mode the capture was taken in, with the
    // widths the firmware's own renderer produced.  The second line tests the
    // longest realistic labels against the whole row: hash + label + size +
    // target + gaps.  (The page is painted once before the media enumeration,
    // with an empty table; logging that geometry would measure nothing, so the
    // log waits for the first paint that has rows.)
    //
    if (!mGfxTableLogged && (mEntryCount != 0)) {
      UINT32  Required;
      UINT32  AllFit;

      mGfxTableLogged = TRUE;

      LogLine (
        "SSE42HV-BOOTMENU: table geometry mode=%dx%d body=%d/65536 x=%d textW=%d hash=%d volX=%d labelMax=%d sizeX=%d sizeMax=%d targetX=%d targetMax=%d targetMaxWidth=%d",
        (UINT32)Sse42HvBootGfxWidth (), (UINT32)Sse42HvBootGfxHeight (),
        BodyScale, X, TextW, HashWidth, VolX, LabelMax, SizeX, SizeWidth,
        TargetX, TargetMax, TargetWidth
        );

      Required = HashWidth + Gap;
      {
        STATIC CONST CHAR8 * CONST  Labels[5] = {
          "PAYLOAD hd2p1",
          "LINPAY hd0p1",
          "CLOVER hd0p1",
          "WINPE hd0p1",
          "MYVOLUME1 hd0p1"
        };
        UINTN  Label;

        AllFit = 1;
        for (Label = 0; Label < ARRAY_SIZE (Labels); Label++) {
          UINT32  Width;
          UINT32  Row;

          Width  = Sse42HvBootGfxTextWidth (SSE42HV_BOOT_FACE_BODY, BodyScale,
                                            Labels[Label]);
          Row    = Required + Width + Gap + SizeWidth + Gap + TargetWidth;
          if (Row > TextW) {
            AllFit = 0;
          }
          LogLine (
            "SSE42HV-BOOTMENU: table label '%a' width=%d rowWidth=%d of %d px %a",
            Labels[Label], Width, Row, TextW, (Row <= TextW) ? "fits" : "OVERFLOW"
            );
        }
      }

      LogLine (
        "SSE42HV-BOOTMENU: table columns hash@%d label@%d size@%d target@%d, label/size/target all fit=%d",
        X, VolX, SizeX, TargetX, AllFit
        );
    }
  }

#ifdef SSE42HV_BOOTMENU_SCREENSHOT
  LogLine ("SSE42HV-BOOTMENU: screenshot present begin");
#endif
  Sse42HvBootGfxPresent ();
#ifdef SSE42HV_BOOTMENU_SCREENSHOT
  {
    UINTN  ShotBytes;
    UINTN  ShotPages;
    UINTN  ShotBuffer;
    UINTN  ShotHeight;
    UINTN   ShotStride;
    UINTN   ShotBpp;
    UINTN   ShotBase;

    Sse42HvBootGfxScreenshotInfo (&ShotBytes, &ShotPages, &ShotBuffer,
                                  &ShotHeight, &ShotStride, &ShotBpp,
                                  &ShotBase);
    LogLine (
      "SSE42HV-BOOTMENU: screenshot present end bytes=%d pages=%d buffer=0x%lx h=%d stride=%d bpp=%d base=0x%lx",
      (UINT32)ShotBytes, (UINT32)ShotPages, (UINT64)ShotBuffer,
      (UINT32)ShotHeight, (UINT32)ShotStride, (UINT32)ShotBpp,
      (UINT64)ShotBase
      );
  }
#endif

#ifdef SSE42HV_BOOTMENU_SCREENSHOT_HOLD
  //
  // TEST ONLY, for the evidence camera: the page is complete, so stop here and
  // let the BX_MEMDUMP hook read the copy at any later time.  Never defined in
  // a shipped build.  The hold waits for a page that has entries: the menu is
  // painted once before the media enumeration (empty table) and once after it,
  // and the evidence is the second page.
  //
  if (mEntryCount != 0) {
    CpuDeadLoop ();
  }
#endif
}

/**
  Repaint only the status line (the one-second countdown must not re-render the
  page: under emulation that is visible, and in a capture it is noise).
**/
STATIC
VOID
PaintGfxStatus (
  VOID
  )
{
  UINT32  Width;
  UINT32  Height;
  UINT32  Margin;
  UINT32  BodyScale;
  UINT32  BodyLine;

  if (!Sse42HvBootGfxActive ()) {
    return;
  }

  Width  = Sse42HvBootGfxWidth ();
  Height = Sse42HvBootGfxHeight ();
  Margin = Width / 32u;
  if (Margin < 12u) {
    Margin = 12u;
  }

  BodyScale = BootMenuBodyScale ();
  BodyLine  = Sse42HvBootGfxLineHeight (SSE42HV_BOOT_FACE_BODY, BodyScale);

  FormatGfxMenu ();

  //
  // Repaint the status band at the same Y and centring PaintGfxMenu() uses:
  // FooterY (support) - BodyLine (copyright) - BodyLine - 6.
  //
  {
    UINT32  StatusY;
    UINT32  StatusWidth;

    StatusY     = Height - Margin - 3u * BodyLine - 6u;
    StatusWidth = Sse42HvBootGfxTextWidth (SSE42HV_BOOT_FACE_BODY, BodyScale,
                                           mGfxStatus);
    if (StatusWidth >= Width) {
      StatusWidth = Width;
    }

    Sse42HvBootGfxFill (Margin, StatusY, Width - 2u * Margin, BodyLine, GFX_MENU_BG);
    (VOID)Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_BODY, BodyScale,
                                  (Width - StatusWidth) / 2u, StatusY,
                                  mGfxStatus, GFX_MENU_MARK);
  }

  Sse42HvBootGfxPresent ();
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

  if (Sse42HvBootGfxActive ()) {
    PaintGfxMenu ();
    return;
  }

  if (mConOutUsable) {
    mConOut->SetCursorPosition (mConOut, 0, 0);
  } else {
    VgaClear ();
  }

  //
  // Row 0 is the build stamp, not blank: on a text-only boot with no serial
  // capture this row is the only place the release identity can be read from
  // the machine itself.  It is painted on every repaint and is not overwritten
  // by PaintProgress(), which only touches ROW_TITLE.
  //
  PaintRow (0, "  " SSE42HV_BOOT_VERSION_LINE);
  PaintRow (ROW_TITLE, "  Sse42Hv Boot Manager - generic legacy-BIOS USB boot image");

  //
  // The alert rows: row 2 above the status block and row 6 below it, both as
  // white-on-red bands.  The driver's own refusal (v60) takes the band when
  // there is one - it is the sentence that turns `NOT ACTIVE` into a bug
  // report; the HYPERVISOR BYPASSED banner uses it otherwise.  Row 6 is also
  // the message row; SetMessage() leaves it alone while either banner is up.
  //
  if (mDiagRefusalSeen) {
    CHAR8  Alert[MENU_COLS + 1];

    AsciiSPrint (Alert, sizeof (Alert), "  %a", mDiagRefusalLine1);
    ScreenRowAttr (2, Alert, MENU_ALERT_ATTR);
  } else if (mBypassCount != 0) {
    ScreenRowAttr (
      2,
      "  HYPERVISOR BYPASSED: \\EFI\\BOOT\\BOOTX64.EFI was replaced",
      MENU_ALERT_ATTR
      );
  } else {
    PaintRow (2, "");
  }

  if (HypervisorActive ()) {
    PaintRow (ROW_HYPERVISOR, "  hypervisor : ACTIVE - KAT passed, VMXON done, S3 policy applied");
  } else {
    //
    // v60: name the cause on the status block itself.  The sentence is bounded
    // to fit the 79-column row (DiagBuildVerdict composes it), and [D] carries
    // the whole story.  The old line was `NOT ACTIVE` and nothing else, which
    // is what made the board a guessing game.
    //
    ScreenRowFormat (ROW_HYPERVISOR, "  hypervisor : NOT ACTIVE - %a", mDiagBannerShort);
  }

  ScreenRowFormat (ROW_CPUS, "  CPUs       : %d logical (ACPI MADT)", (UINT32)mEnabledCpus);

  if (mS3Armed) {
    ScreenRowFormat (ROW_S3, "  S3         : armed (ACPI rev %d, \\_S3 present in the DSDT)", (UINT32)mAcpiRevision);
  } else {
    ScreenRowFormat (ROW_S3, "  S3         : refused or absent (ACPI rev %d, no \\_S3 in the DSDT)", (UINT32)mAcpiRevision);
  }

  if (mDiagRefusalSeen) {
    CHAR8  Detail[MENU_COLS + 1];

    AsciiSPrint (Detail, sizeof (Detail), "  %a", mDiagRefusalLine2);
    ScreenRowAttr (ROW_MESSAGE, Detail, MENU_ALERT_ATTR);
  } else if (mBypassCount != 0) {
    ScreenRowAttr (
      ROW_MESSAGE,
      "  (size/digest) boots without the hypervisor; [A] [I] repairs",
      MENU_ALERT_ATTR
      );
  } else {
    PaintRow (ROW_MESSAGE, "");
  }

  ScreenRowFormat (ROW_TABLE_HEADER, "  %-2a %-21a %5a  %a", "#", "volume", "size", "boot target");

  if (mSelected < mFirstVisible) {
    mFirstVisible = mSelected;
  }

  if ((mEntryCount > 0) && (mSelected >= mFirstVisible + MENU_TEXT_TABLE_ROWS)) {
    mFirstVisible = mSelected - MENU_TEXT_TABLE_ROWS + 1;
  }

  for (Row = 0; Row < MENU_TEXT_TABLE_ROWS; Row++) {
    CHAR8  RowText[MENU_COLS + 1];

    Index = mFirstVisible + Row;

    if (Index >= mEntryCount) {
      PaintRow (ROW_TABLE_FIRST + Row, "");
      continue;
    }

    AsciiSPrint (
      RowText,
      sizeof (RowText),
      "  %a %-2d %-21s %4dM  %s (%s)",
      mEntryBypassed[Index] ? "!" : ((Index == mSelected) ? ">" : " "),
      (UINT32)(Index + 1),
      mEntries[Index].Volume,
      (UINT32)(mEntries[Index].VolumeBytes >> 20),
      mEntries[Index].Path,
      mEntries[Index].What
      );

    if (mEntryBypassed[Index]) {
      ScreenRowAttr (ROW_TABLE_FIRST + Row, RowText, MENU_WARN_ATTR);
    } else {
      PaintRow (ROW_TABLE_FIRST + Row, RowText);
    }
  }

  //
  // Supported keys, as attribute runs: the bracketed key names are white on
  // blue, the words around them the console's light grey on black.  The 80x25
  // path has one attribute per cell, so this is the same split the graphics
  // page draws - not a whole-row band.  Two rows: the shipped one-row line was
  // longer than the screen (see mTextKeysRuns).
  //
  ScreenRowRuns (ROW_KEYS, mTextKeysRuns, ARRAY_SIZE (mTextKeysRuns));
  ScreenRowRuns (ROW_KEYS_2, mTextKeysRuns2, ARRAY_SIZE (mTextKeysRuns2));
  PaintStatusRow ();
  if ((mBypassCount == 0) && !mDiagRefusalSeen) {
    PaintRow (ROW_MESSAGE, "");
  }

  //
  // Two centred footer lines, the same words as the graphics page.  VGA has no
  // #FFE87C/#FFA64D and no #A0A0A0: 0x0E (yellow) and 0x06 (brown, the closest
  // attribute to orange) are the substitutions, stated in docs/screenshots/
  // README.md.  The support sentence is 89 characters and does not fit the
  // 79-column console, so the text fallback keeps the URL on its own line
  // rather than truncating it.
  //
  PaintCenteredRow (ROW_COPYRIGHT, SSE42HV_COPYRIGHT_LINE, MENU_COPYRIGHT_ATTR);
  PaintCenteredRow (ROW_SUPPORT,
                    "Support us: " SSE42HV_SUPPORT_URL,
                    MENU_SUPPORT_ATTR);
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
  if (Sse42HvBootGfxActive ()) {
    PaintGfxStatus ();
    return;
  }

  if (mEnumerating) {
    CHAR8  Buffer[MENU_COLS + 1];

    AsciiSPrint (
      Buffer,
      sizeof (Buffer),
      "Scanning boot media (%a): %d volume(s), %d entry(ies) - please wait",
      (mProgressWhat[0] != '\0') ? mProgressWhat : "working",
      (UINT32) mProgressVolumes,
      (UINT32) mProgressEntries
      );
    PaintCenteredRow (ROW_STATUS, Buffer, MENU_TEXT_ATTR);
  } else if (mEntryCount == 0) {
    PaintCenteredRow (ROW_STATUS, DiagEmptyStatus (), MENU_TEXT_ATTR);
  } else if (!HypervisorActive ()) {
    //
    // The offer, when (and only when) the precondition set holds: the ROM was
    // read, the bit derived, the checksum verified on this machine, and the
    // firmware locked the feature off.  A previous attempt being present on
    // the medium suppresses the offer and shows what happened instead.
    //
    if (VtxOfferAvailable ()) {
      PaintCenteredRow (
        ROW_STATUS,
        "virtualization locked off - [V] for the one-bit NVRAM change",
        MENU_ALERT_ATTR
        );
    } else if (mVtxReport[0] != 0) {
      PaintCenteredRow (ROW_STATUS, mVtxReport, MENU_ALERT_ATTR);
    } else if (mGateOverrideArmed) {
      CHAR8  Buffer[MENU_COLS + 1];

      AsciiSPrint (
        Buffer, sizeof (Buffer),
        "OVERRIDE ARMED: [Y] boots entry %d natively - no SSE4.2/POPCNT/XSAVE",
        (UINT32)(mSelected + 1)
        );
      PaintCenteredRow (ROW_STATUS, Buffer, MENU_ALERT_ATTR);
    } else {
      PaintCenteredRow (
        ROW_STATUS,
        "HYPERVISOR REFUSED - [O] to override, [D] for the facts",
        MENU_ALERT_ATTR
        );
    }
  } else if ((mBypassCount != 0) && (AutoBootEntry () == MENU_MAX_ENTRIES)) {
    PaintCenteredRow (
      ROW_STATUS,
      "Every entry is bypassed - press Enter to boot one anyway",
      MENU_ALERT_ATTR
      );
  } else if (mConfigTimeout == 0) {
    CHAR8  Buffer[MENU_COLS + 1];

    AsciiSPrint (
      Buffer, sizeof (Buffer),
      "Select entry %d of %d and press Enter (timeout 0 = wait for a key)",
      (UINT32)(mSelected + 1),
      (UINT32)mEntryCount
      );
    PaintCenteredRow (ROW_STATUS, Buffer, MENU_TEXT_ATTR);
  } else if (mCountdown > 0) {
    CHAR8  Buffer[MENU_COLS + 1];

    AsciiSPrint (
      Buffer, sizeof (Buffer),
      "Booting entry %d of %d in %d s (any key cancels)",
      (UINT32)(mSelected + 1),
      (UINT32)mEntryCount,
      (UINT32)mCountdown
      );
    PaintCenteredRow (ROW_STATUS, Buffer, MENU_TEXT_ATTR);
  } else {
    CHAR8  Buffer[MENU_COLS + 1];

    AsciiSPrint (
      Buffer, sizeof (Buffer),
      "Selected entry %d of %d - press Enter to boot",
      (UINT32)(mSelected + 1),
      (UINT32)mEntryCount
      );
    PaintCenteredRow (ROW_STATUS, Buffer, MENU_TEXT_ATTR);
  }
}

/**
  Paint the WORKING page: what the menu is doing, how much it has found, and
  the fact that the countdown is not running yet.

  This is the fix for the board's "the menu appears with no selectable items and
  ~20 s later two entries appear": the page used to be painted before the first
  volume was opened and looked exactly like a finished, empty result.  A stage
  that can be slow now has a screen that says so, and the counters give the
  operator (and a photograph) the progress a silent table cannot.

  Text mode paints only the rows that carry the sentence: repainting the whole
  80x25 table at every progress point would cost more than the scan it reports.
**/
STATIC
VOID
PaintProgress (
  IN CONST CHAR8  *What,
  IN UINTN        Volumes,
  IN UINTN        Entries
  )
{
  CHAR8  Buffer[MENU_COLS + 1];

  AsciiSPrint (mProgressWhat, sizeof (mProgressWhat), "%a", What);
  mProgressVolumes = Volumes;
  mProgressEntries = Entries;
  mEnumerating     = TRUE;

  if (Sse42HvBootGfxActive ()) {
    PaintGfxMenu ();
    return;
  }

  PaintRow (ROW_TITLE, "  Sse42Hv Boot Manager - searching for bootable media");
  AsciiSPrint (
    Buffer,
    sizeof (Buffer),
    "%a: %d volume(s), %d entr(ies) - please wait",
    What,
    (UINT32) Volumes,
    (UINT32) Entries
    );
  PaintCenteredRow (ROW_STATUS, Buffer, MENU_TEXT_ATTR);
  PaintCenteredRow (
    ROW_MESSAGE,
    "the countdown does not run until the list is complete",
    MENU_TEXT_ATTR
    );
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

  //
  // gBS->SetTimer() takes 100 ns units.  The countdown used to pass 100 * 1000
  // here, which is 10 ms, not 100 ms: every "one second" tick in RunMenu was
  // ten times too fast, so the 10 s countdown expired in about one second after
  // the entries appeared - the board's "it waits ~2 s and boots one by itself".
  // 100 ms = 1,000,000 units.
  //
  #define MENU_TIMER_SLICE_100NS  1000000ULL

  Status = gBS->SetTimer (Timer, TimerPeriodic, MENU_TIMER_SLICE_100NS);
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (Timer);
    for (Slices = 0; Slices * 10 < TimeoutMs; Slices++) {
      if (!EFI_ERROR (mConIn->ReadKeyStroke (mConIn, Key))) {
        return TRUE;
      }

      gBS->Stall (10 * 1000);
    }

    return FALSE;
  }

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

      //
      // The console signalled a key but had none to give.  That is not a timer
      // slice: counting it would make WaitForKey(1000) return after ~0 ms and
      // the countdown would run at the speed of the loop again.  Wait for the
      // timer.
      //
      continue;
    }

    //
    // Only the timer event advances time.
    //
    Slices++;
  }

  gBS->CloseEvent (Timer);

#if defined(SSE42HV_BOOTMENU_TIMER_PROOF)
  //
  // TEST BUILD ONLY: prove the reset path with no keyboard.  The DUET console
  // this menu ships on does not accept the emulator's injected scancodes, so a
  // timed key is delivered through the same return path a real key takes: this
  // function reports a key and the key loop resets the countdown.  It runs only
  // on the one-second WaitForKey calls the menu loop makes (TimeoutMs >= 1000),
  // so screen prompts that use WaitForKey for a long confirmation are not
  // affected.  Never defined in a shipped build.
  //
  if (TimeoutMs >= 1000) {
    STATIC UINTN  Injection;

    Injection++;
    ZeroMem (Key, sizeof (*Key));
    if ((Injection & 1) != 0) {
      Key->ScanCode = SCAN_DOWN;        // cursor movement must reset the timer
    } else {
      Key->UnicodeChar = L'x';          // so must an ordinary character
    }

    LogLine (
      "SSE42HV-BOOTMENU: timer-proof inject %d scan=0x%x char=0x%x",
      (UINT32) Injection,
      (UINT32) Key->ScanCode,
      (UINT32) Key->UnicodeChar
      );
    return TRUE;
  }
#endif

  return FALSE;
}

//
// ---------------------------------------------------------------------------
// Persistent configuration on the boot medium (\SSE42HV\BOOTMENU.CFG).
//
// The two parameters are the ones the menu actually acts on: the timeout
// before an entry auto-boots, and which entry auto-boots.  The file is plain
// text with `key=value` lines and `#` comments, is parsed forgivingly (an
// unknown key is ignored, an invalid value falls back to its default and is
// logged), and is never a reason to refuse a boot: every load path ends with a
// usable set of values.
// ---------------------------------------------------------------------------
//

/**
  Is every character of this (already trimmed) value an ASCII digit?
**/
STATIC
BOOLEAN
ConfigAllDigits (
  IN CONST CHAR8  *Text
  )
{
  UINTN  Index;

  if (Text[0] == '\0') {
    return FALSE;
  }

  for (Index = 0; Text[Index] != '\0'; Index++) {
    if ((Text[Index] < '0') || (Text[Index] > '9')) {
      return FALSE;
    }
  }

  return TRUE;
}

/**
  Parse a decimal string with a bound, saturating rather than wrapping: a
  100-digit value becomes Max, not some other number.
**/
STATIC
UINTN
ConfigParseNumber (
  IN CONST CHAR8  *Text,
  IN UINTN        Max
  )
{
  UINTN  Value;
  UINTN  Index;

  Value = 0;
  for (Index = 0; Text[Index] >= '0' && Text[Index] <= '9'; Index++) {
    if (Value > (Max / 10u)) {
      return Max;
    }

    Value = Value * 10u + (UINTN)(Text[Index] - '0');
    if (Value > Max) {
      return Max;
    }
  }

  return Value;
}

/**
  Case-insensitive compare of an ASCII key or value (and of the ASCII text the
  configuration screen types).
**/
STATIC
BOOLEAN
ConfigTextEquals (
  IN CONST CHAR8  *Left,
  IN CONST CHAR8  *Right
  )
{
  UINTN  Index;
  CHAR8  A;
  CHAR8  B;

  for (Index = 0; ; Index++) {
    A = Left[Index];
    B = Right[Index];

    if ((A >= 'a') && (A <= 'z')) {
      A = (CHAR8)(A - 'a' + 'A');
    }

    if ((B >= 'a') && (B <= 'z')) {
      B = (CHAR8)(B - 'a' + 'A');
    }

    if (A != B) {
      return FALSE;
    }

    if (A == '\0') {
      return TRUE;
    }
  }
}

/**
  Trim leading and trailing spaces/tabs of one line in place, returning its
  length.  Text is not copied: the caller parses in place.
**/
STATIC
UINTN
ConfigTrim (
  IN OUT CHAR8  *Text,
  OUT    CHAR8  **Start
  )
{
  CHAR8  *First;
  CHAR8  *Last;

  First = Text;
  while ((*First == ' ') || (*First == '\t')) {
    First++;
  }

  Last = First;
  while (*Last != '\0') {
    Last++;
  }

  while ((Last > First) && ((Last[-1] == ' ') || (Last[-1] == '\t'))) {
    Last--;
  }

  *Last = '\0';
  *Start = First;
  return (UINTN)(Last - First);
}

/**
  Parse one configuration buffer.  Text is modified (lines are terminated in
  place).  Values that cannot be used leave their default in place and are
  logged.  Returns nothing: the caller always ends up with valid settings.
**/
STATIC
VOID
ConfigParseText (
  IN OUT CHAR8   *Text,
  IN     UINTN   Length,
  OUT    UINTN   *Timeout,
  OUT    CHAR16  *DefaultText,
  OUT    BOOLEAN *SawTimeout,
  OUT    BOOLEAN *SawDefault
  )
{
  CHAR8  *Line;
  CHAR8  *Next;
  CHAR8  *Equals;
  CHAR8  *Key;
  CHAR8  *Value;
  UINTN  Index;

  *SawTimeout = FALSE;
  *SawDefault = FALSE;

  //
  // A UTF-8 BOM is what a Windows editor may prepend; ignore it rather than
  // turning the first key into an unknown one.
  //
  if ((Length >= 3) &&
      ((UINT8)Text[0] == 0xEF) && ((UINT8)Text[1] == 0xBB) && ((UINT8)Text[2] == 0xBF))
  {
    Text   += 3;
    Length -= 3;
  }

  Line = Text;
  while (*Line != '\0') {
    CHAR8  *LineStart;

    Next = Line;
    while ((*Next != '\0') && (*Next != '\r') && (*Next != '\n')) {
      Next++;
    }

    if (*Next == '\r') {
      *Next++ = '\0';
      if (*Next == '\n') {
        *Next = '\0';
        Next++;
      }
    } else if (*Next == '\n') {
      *Next++ = '\0';
    }

    if (ConfigTrim (Line, &LineStart) == 0) {
      Line = Next;
      continue;
    }

    if ((LineStart[0] == '#') || (LineStart[0] == ';')) {
      Line = Next;
      continue;
    }

    Equals = LineStart;
    while ((*Equals != '\0') && (*Equals != '=')) {
      Equals++;
    }

    if (*Equals != '=') {
      LogLine ("SSE42HV-BOOTMENU: config: ignoring line without '=' (%a)", LineStart);
      Line = Next;
      continue;
    }

    *Equals = '\0';
    Key     = LineStart;
    Value   = Equals + 1;
    (VOID)ConfigTrim (Key, &Key);
    (VOID)ConfigTrim (Value, &Value);

    if (ConfigTextEquals (Key, "Timeout")) {
      if (!ConfigAllDigits (Value)) {
        LogLine (
          "SSE42HV-BOOTMENU: config: Timeout='%a' is not a whole number of seconds - using %d",
          Value,
          (UINT32)MENU_TIMEOUT_SECS
          );
      } else {
        *Timeout    = ConfigParseNumber (Value, MENU_TIMEOUT_MAX);
        *SawTimeout = TRUE;
        LogLine ("SSE42HV-BOOTMENU: config: Timeout=%d s%a", (UINT32)*Timeout,
                 (*Timeout == 0) ? " (wait for a key)" : "");
      }
    } else if (ConfigTextEquals (Key, "DefaultEntry")) {
      if (Value[0] == '\0') {
        LogLine ("SSE42HV-BOOTMENU: config: DefaultEntry is empty - using entry 1");
      } else {
        for (Index = 0; (Index + 1 < MENU_CONFIG_VALUE_MAX) && (Value[Index] != '\0'); Index++) {
          DefaultText[Index] = (CHAR16)(UINT8)Value[Index];
        }

        DefaultText[Index] = L'\0';
        *SawDefault        = TRUE;
        LogLine ("SSE42HV-BOOTMENU: config: DefaultEntry='%s'", DefaultText);
      }
    } else {
      LogLine ("SSE42HV-BOOTMENU: config: ignoring unknown key '%a'", Key);
    }

    Line = Next;
  }
}

/**
  Read one candidate file into Buffer.  Returns the byte count, or 0 when the
  file is absent, empty or cannot be read.  A file longer than the buffer is
  read up to the buffer's limit and the truncation is logged (a settings file
  that large is not one this code wrote).
**/
STATIC
UINTN
ConfigReadFile (
  IN  EFI_FILE_PROTOCOL  *Root,
  IN  CONST CHAR16       *Path,
  OUT CHAR8              *Buffer,
  IN  UINTN              BufferSize
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *File;
  UINTN              Read;
  UINTN              Total;
  UINTN              Extra;
  CHAR8              Probe[16];

  File = NULL;
  Status = Root->Open (Root, &File, (CHAR16 *)Path, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status) || (File == NULL)) {
    return 0;
  }

  if (EFI_ERROR (File->SetPosition (File, 0))) {
    File->Close (File);
    return 0;
  }

  Total = 0;
  while (Total + 1 < BufferSize) {
    Read = BufferSize - 1 - Total;
    Status = File->Read (File, &Read, Buffer + Total);
    if (EFI_ERROR (Status) || (Read == 0)) {
      break;
    }

    Total += Read;
  }

  Buffer[Total] = '\0';

  //
  // Is there more?  A file bigger than the buffer is truncated for parsing but
  // reported, so a hand-edited mistake is visible instead of silent.
  //
  Extra = 0;
  Read  = sizeof (Probe);
  if (!EFI_ERROR (File->Read (File, &Read, Probe))) {
    Extra = Read;
  }

  File->Close (File);

  if (Extra != 0) {
    LogLine (
      "SSE42HV-BOOTMENU: config: %s is larger than %d bytes - reading the first %d",
      Path,
      (UINT32)BufferSize,
      (UINT32)Total
      );
  }

  return Total;
}

/**
  Load the configuration from the volume this boot manager was loaded from.
  Tries the current generation, then the previous one, then defaults; always
  leaves a usable Timeout and DefaultEntry.
**/
STATIC
VOID
ConfigLoad (
  VOID
  )
{
  EFI_HANDLE                       Volume;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *SimpleFs;
  EFI_FILE_PROTOCOL                *Root;
  CHAR8                            *Text;
  UINTN                            Length;
  UINTN                            Timeout;
  BOOLEAN                          SawTimeout;
  BOOLEAN                          SawDefault;

  mConfigTimeout      = MENU_TIMEOUT_SECS;
  mConfigDefaultIndex = 0;
  mConfigLoaded       = FALSE;
  mConfigFromOld      = FALSE;
  mConfigWritable     = TRUE;
  mConfigNote[0]      = '\0';
  UnicodeSPrint (mConfigDefaultText, sizeof (mConfigDefaultText), L"1");

  Volume    = (mSelfImage != NULL) ? mSelfImage->DeviceHandle : NULL;
  SimpleFs  = NULL;
  Root      = NULL;
  Text      = NULL;

  if (Volume == NULL) {
    LogLine ("SSE42HV-BOOTMENU: config: no boot volume - defaults in use");
    return;
  }

  {
    UINT64  VolumeBytes;

    VolumeInfo (Volume, 0, mSelfVolumeLabel, &VolumeBytes);
  }

  if (EFI_ERROR (gBS->HandleProtocol (Volume, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&SimpleFs)) ||
      (SimpleFs == NULL) ||
      EFI_ERROR (SimpleFs->OpenVolume (SimpleFs, &Root)) ||
      (Root == NULL))
  {
    LogLine ("SSE42HV-BOOTMENU: config: the boot volume has no file system - defaults in use");
    return;
  }

  Text = AllocatePool (MENU_CONFIG_MAX);
  if (Text == NULL) {
    Root->Close (Root);
    LogLine ("SSE42HV-BOOTMENU: config: no pool for the settings buffer - defaults in use");
    return;
  }

  Timeout = MENU_TIMEOUT_SECS;
  UnicodeSPrint (mConfigDefaultText, sizeof (mConfigDefaultText), L"1");

  Length = ConfigReadFile (Root, MENU_CONFIG_PATH, Text, MENU_CONFIG_MAX);
  if (Length == 0) {
    Length = ConfigReadFile (Root, MENU_CONFIG_OLD, Text, MENU_CONFIG_MAX);
    if (Length != 0) {
      mConfigFromOld = TRUE;
    }
  }

  if (Length == 0) {
    LogLine (
      "SSE42HV-BOOTMENU: config: %s absent - using defaults (timeout=%d default=1)",
      MENU_CONFIG_PATH,
      (UINT32)MENU_TIMEOUT_SECS
      );
  } else {
    ConfigParseText (Text, Length, &Timeout, mConfigDefaultText, &SawTimeout, &SawDefault);
    mConfigTimeout = Timeout;
    mConfigLoaded  = TRUE;
    if (!SawTimeout) {
      LogLine (
        "SSE42HV-BOOTMENU: config: no Timeout key - using %d s",
        (UINT32)MENU_TIMEOUT_SECS
        );
    }

    if (!SawDefault) {
      UnicodeSPrint (mConfigDefaultText, sizeof (mConfigDefaultText), L"1");
      LogLine ("SSE42HV-BOOTMENU: config: no DefaultEntry key - using entry 1");
    }

    AsciiSPrint (
      mConfigNote,
      sizeof (mConfigNote),
      "timeout=%d default=%s",
      (UINT32)mConfigTimeout,
      mConfigDefaultText
      );
    LogLine (
      "SSE42HV-BOOTMENU: config: loaded %a%a from %s (%d bytes)",
      mConfigNote,
      mConfigFromOld ? " (previous generation: the current file was unreadable)" : "",
      mConfigFromOld ? MENU_CONFIG_OLD : MENU_CONFIG_PATH,
      (UINT32)Length
      );
  }

  FreePool (Text);
  Root->Close (Root);
}

/**
  Turn mConfigDefaultText into a 1-based entry index.  Called after the entry
  list exists (and after every rescan).  Accepts a number, a volume label or a
  boot target path; an unmatched value keeps entry 1 and is logged.
**/
STATIC
VOID
ConfigResolveDefault (
  VOID
  )
{
  CHAR8  Ascii[MENU_CONFIG_VALUE_MAX];
  UINTN  Index;
  UINTN  Number;
  BOOLEAN Digits;

  mConfigDefaultIndex = 0;

  if (mEntryCount == 0) {
    LogLine ("SSE42HV-BOOTMENU: config: no entries to apply DefaultEntry='%s' to", mConfigDefaultText);
    return;
  }

  for (Index = 0; (Index + 1 < MENU_CONFIG_VALUE_MAX) && (mConfigDefaultText[Index] != L'\0'); Index++) {
    Ascii[Index] = (CHAR8)mConfigDefaultText[Index];
  }

  Ascii[Index] = '\0';
  Digits       = ConfigAllDigits (Ascii);

  if (Digits) {
    Number = ConfigParseNumber (Ascii, mEntryCount);
    if ((Number >= 1) && (Number <= mEntryCount)) {
      mConfigDefaultIndex = Number;
      LogLine (
        "SSE42HV-BOOTMENU: config: DefaultEntry=%d -> entry %d (%s)",
        (UINT32)Number,
        (UINT32)Number,
        mEntries[Number - 1].Volume
        );
      return;
    }

    LogLine (
      "SSE42HV-BOOTMENU: config: DefaultEntry=%d is outside 1..%d - using entry 1",
      (UINT32)Number,
      (UINT32)mEntryCount
      );
    mConfigDefaultIndex = 1;
    return;
  }

  for (Index = 0; Index < mEntryCount; Index++) {
    if (PathEquals (mEntries[Index].Volume, mConfigDefaultText) ||
        PathEquals (mEntries[Index].Path, mConfigDefaultText))
    {
      mConfigDefaultIndex = Index + 1;
      LogLine (
        "SSE42HV-BOOTMENU: config: DefaultEntry='%s' -> entry %d (%s)",
        mConfigDefaultText,
        (UINT32)(Index + 1),
        mEntries[Index].Path
        );
      return;
    }
  }

  LogLine (
    "SSE42HV-BOOTMENU: config: DefaultEntry='%s' matches no entry - using entry 1",
    mConfigDefaultText
    );
  mConfigDefaultIndex = 1;
}

/**
  Make sure \SSE42HV exists.  Idempotent; the install feature creates the same
  directory for its backups.
**/
STATIC
EFI_STATUS
ConfigEnsureDir (
  IN EFI_FILE_PROTOCOL  *Root
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *Directory;

  Directory = NULL;
  Status    = Root->Open (Root, &Directory, MENU_CONFIG_DIR, EFI_FILE_MODE_READ, 0);
  if (!EFI_ERROR (Status) && (Directory != NULL)) {
    Directory->Close (Directory);
    return EFI_SUCCESS;
  }

  Directory = NULL;
  Status    = Root->Open (
                       Root,
                       &Directory,
                       MENU_CONFIG_DIR,
                       EFI_FILE_MODE_CREATE | EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE,
                       EFI_FILE_DIRECTORY
                       );
  if (EFI_ERROR (Status)) {
    LogLine ("SSE42HV-BOOTMENU: config: cannot create %s (%r)", MENU_CONFIG_DIR, Status);
    return Status;
  }

  if (Directory != NULL) {
    Directory->Close (Directory);
  }

  return EFI_SUCCESS;
}

/**
  Delete a file if it is there; EFI_NOT_FOUND is success for this caller.
**/
STATIC
EFI_STATUS
ConfigDeleteFile (
  IN EFI_FILE_PROTOCOL  *Root,
  IN CONST CHAR16       *Path
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *File;

  File   = NULL;
  Status = Root->Open (Root, &File, (CHAR16 *)Path, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
  if (EFI_ERROR (Status) || (File == NULL)) {
    return (Status == EFI_NOT_FOUND) ? EFI_SUCCESS : Status;
  }

  Status = File->Delete (File);
  return Status;
}

/**
  Rename OldPath to NewPath.  FAT has no atomic replace: this is a
  directory-entry update, which is why the caller keeps a second generation.
**/
STATIC
EFI_STATUS
ConfigRenameFile (
  IN EFI_FILE_PROTOCOL  *Root,
  IN CONST CHAR16       *OldPath,
  IN CONST CHAR16       *NewPath
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *File;
  EFI_FILE_INFO      *Info;
  UINT8              Buffer[sizeof (EFI_FILE_INFO) + 160];
  UINTN              Size;
  UINTN              Length;

  File   = NULL;
  Status = Root->Open (Root, &File, (CHAR16 *)OldPath, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
  if (EFI_ERROR (Status) || (File == NULL)) {
    return (Status == EFI_NOT_FOUND) ? EFI_NOT_FOUND : Status;
  }

  //
  // Start from the file's CURRENT EFI_FILE_INFO and change only the name.
  // EnhancedFatDxe applies FileSize/attributes/times from this buffer, so a
  // hand-built structure with zeros renames the file AND truncates it to zero -
  // measured on the DUET firmware as a 0-byte BOOTMENU.CFG after a "successful"
  // rename.  GetInfo() gives the size, times and attributes to preserve.
  //
  Size   = sizeof (Buffer);
  Status = File->GetInfo (File, &gEfiFileInfoGuid, &Size, Buffer);
  if (EFI_ERROR (Status)) {
    File->Close (File);
    return Status;
  }

  Length = StrLen ((CHAR16 *)NewPath);
  if ((SIZE_OF_EFI_FILE_INFO + (Length + 1) * sizeof (CHAR16)) > sizeof (Buffer)) {
    File->Close (File);
    return EFI_BUFFER_TOO_SMALL;
  }

  Info         = (EFI_FILE_INFO *)Buffer;
  Info->Size   = SIZE_OF_EFI_FILE_INFO + (Length + 1) * sizeof (CHAR16);
  CopyMem (Info->FileName, NewPath, (Length + 1) * sizeof (CHAR16));

  Status = File->SetInfo (File, &gEfiFileInfoGuid, Info->Size, Buffer);
  File->Close (File);
  return Status;
}

/**
  Write Text to Path, flush it, and read it back; no rename happens here, so a
  failure leaves whatever was there untouched.
**/
STATIC
EFI_STATUS
ConfigWriteVerified (
  IN EFI_FILE_PROTOCOL  *Root,
  IN CONST CHAR16       *Path,
  IN CONST CHAR8        *Text,
  IN UINTN              Length
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *File;
  UINTN              Written;
  UINT8              ReadBack[MENU_CONFIG_VALUE_MAX * 8];

  //
  // Start from an empty file: a shorter save over an older, longer one would
  // otherwise leave the old tail in place.  A failed delete of a file that is
  // not there is not an error.
  //
  (VOID)ConfigDeleteFile (Root, Path);

  File   = NULL;
  Status = Root->Open (
                   Root,
                   &File,
                   (CHAR16 *)Path,
                   EFI_FILE_MODE_CREATE | EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE,
                   0
                   );
  if (EFI_ERROR (Status) || (File == NULL)) {
    LogLine ("SSE42HV-BOOTMENU: config: open %s for write failed (%r)", Path, Status);
    return EFI_DEVICE_ERROR;
  }

  Status = File->SetPosition (File, 0);
  if (!EFI_ERROR (Status)) {
    Written = Length;
    Status  = File->Write (File, &Written, (VOID *)(UINTN)Text);
    if (!EFI_ERROR (Status) && (Written != Length)) {
      LogLine ("SSE42HV-BOOTMENU: config: short write %d of %d", (UINT32)Written, (UINT32)Length);
      Status = EFI_DEVICE_ERROR;
    }

    if (EFI_ERROR (Status)) {
      LogLine ("SSE42HV-BOOTMENU: config: write %s failed (%r)", Path, Status);
    }
  }

  if (!EFI_ERROR (Status)) {
    Status = File->Flush (File);
    if (EFI_ERROR (Status)) {
      LogLine ("SSE42HV-BOOTMENU: config: flush %s failed (%r)", Path, Status);
    }
  }

  if (!EFI_ERROR (Status)) {
    if (Length > sizeof (ReadBack)) {
      Status = EFI_DEVICE_ERROR;
    } else {
      Status = File->SetPosition (File, 0);
      if (!EFI_ERROR (Status)) {
        Written = Length;
        Status  = File->Read (File, &Written, ReadBack);
        if (!EFI_ERROR (Status) && ((Written != Length) || (CompareMem (ReadBack, Text, Length) != 0))) {
          LogLine (
            "SSE42HV-BOOTMENU: config: read-back of %s differs (%d of %d bytes)",
            Path, (UINT32)Written, (UINT32)Length
            );
          Status = EFI_DEVICE_ERROR;
        } else if (EFI_ERROR (Status)) {
          LogLine ("SSE42HV-BOOTMENU: config: read-back of %s failed (%r)", Path, Status);
        }
      }
    }
  }

  File->Close (File);
  return Status;
}

/**
  Write a raw text buffer to the configuration path, through the same verified
  temp-file + rename path a save uses.  Only the test-only autotest calls this,
  to plant a deliberately broken file and then prove the reader ignores it.
**/
STATIC
EFI_STATUS
ConfigStoreRaw (
  IN CONST CHAR8  *Text,
  IN UINTN        Length
  )
{
  EFI_HANDLE                       Volume;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *SimpleFs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_STATUS                       Status;

  Volume   = (mSelfImage != NULL) ? mSelfImage->DeviceHandle : NULL;
  SimpleFs = NULL;
  Root     = NULL;

  if (Volume == NULL) {
    return EFI_NOT_FOUND;
  }

  if (EFI_ERROR (gBS->HandleProtocol (Volume, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&SimpleFs)) ||
      (SimpleFs == NULL) ||
      EFI_ERROR (SimpleFs->OpenVolume (SimpleFs, &Root)) ||
      (Root == NULL))
  {
    return EFI_NOT_FOUND;
  }

  Status = ConfigEnsureDir (Root);
  if (!EFI_ERROR (Status)) {
    Status = ConfigWriteVerified (Root, MENU_CONFIG_PATH, Text, Length);
  }

  Root->Close (Root);
  return Status;
}

/**
  Serialize the settings into the on-disk form.  One place, so the file the
  screen writes and the file the documentation shows cannot drift.
**/STATIC
UINTN
ConfigSerialize (
  OUT CHAR8  *Text,
  IN  UINTN  Size
  )
{
  UINTN  Length;
  UINTN  Used;

  Used = 0;
  Length = AsciiSPrint (
             Text + Used,
             Size - Used,
             "# Sse42Hv boot manager settings - stored on this boot medium.\r\n"
             "# Written by the boot manager (C on the menu); safe to edit by hand.\r\n"
             "# Timeout: seconds before the default entry boots; 0 = wait for a key.\r\n"
             "# DefaultEntry: 1-based menu entry, a volume label, or a boot target path.\r\n"
             );
  if ((Length == 0) || (Length >= Size - Used)) {
    return 0;
  }

  Used += Length;

  Length = AsciiSPrint (Text + Used, Size - Used, "Timeout=%d\r\n", (UINT32)mConfigTimeout);
  if ((Length == 0) || (Length >= Size - Used)) {
    return 0;
  }

  Used += Length;

  Length = AsciiSPrint (Text + Used, Size - Used, "DefaultEntry=%s\r\n", mConfigDefaultText);
  if ((Length == 0) || (Length >= Size - Used)) {
    return 0;
  }

  Used += Length;
  return Used;
}

/**
  Save the settings.  Write + flush + read-back BOOTMENU.TMP, move the current
  generation to BOOTMENU.OLD, move TMP into place, drop OLD.  On a read-only
  medium nothing is lost: the caller keeps the values in memory for the
  session and the screen says they will not persist.
**/
STATIC
BOOLEAN
ConfigSave (
  OUT EFI_STATUS  *StatusOut
  )
{
  EFI_HANDLE                       Volume;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *SimpleFs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_STATUS                       Status;
  CHAR8                            Text[512];
  UINTN                            Length;
  UINT8                            ReadBack[512];
  UINTN                            Read;

  *StatusOut = EFI_SUCCESS;
  Volume     = (mSelfImage != NULL) ? mSelfImage->DeviceHandle : NULL;
  SimpleFs   = NULL;
  Root       = NULL;

  if (Volume == NULL) {
    *StatusOut = EFI_NOT_FOUND;
    return FALSE;
  }

  if (EFI_ERROR (gBS->HandleProtocol (Volume, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&SimpleFs)) ||
      (SimpleFs == NULL) ||
      EFI_ERROR (SimpleFs->OpenVolume (SimpleFs, &Root)) ||
      (Root == NULL))
  {
    *StatusOut = EFI_NOT_FOUND;
    return FALSE;
  }

  Length = ConfigSerialize (Text, sizeof (Text));
  if (Length == 0) {
    Root->Close (Root);
    *StatusOut = EFI_BAD_BUFFER_SIZE;
    return FALSE;
  }

  LogLine ("SSE42HV-BOOTMENU: config: saving %d bytes to %s", (UINT32)Length, MENU_CONFIG_PATH);

  Status = ConfigEnsureDir (Root);
  if (EFI_ERROR (Status)) {
    LogLine ("SSE42HV-BOOTMENU: config: cannot create %s (%r) - settings are session-only",
             MENU_CONFIG_DIR, Status);
    Root->Close (Root);
    *StatusOut = Status;
    return FALSE;
  }

  Status = ConfigWriteVerified (Root, MENU_CONFIG_TMP, Text, Length);
  LogLine ("SSE42HV-BOOTMENU: config: tmp write status=%r", Status);
  if (EFI_ERROR (Status)) {
    LogLine ("SSE42HV-BOOTMENU: config: writing %s failed (%r) - settings are session-only",
             MENU_CONFIG_TMP, Status);
    (VOID)ConfigDeleteFile (Root, MENU_CONFIG_TMP);
    Root->Close (Root);
    *StatusOut = Status;
    return FALSE;
  }

  //
  // Keep the previous generation under BOOTMENU.OLD while the current name is
  // replaced.  rename() is a metadata operation; when this firmware cannot
  // rename, fall back to delete + rename, which leaves a short window where
  // only TMP exists - still a complete file, and still read back below.
  //
  (VOID)ConfigDeleteFile (Root, MENU_CONFIG_OLD);
  Status = ConfigRenameFile (Root, MENU_CONFIG_PATH, MENU_CONFIG_OLD);
  LogLine ("SSE42HV-BOOTMENU: config: move current generation status=%r", Status);
  if (EFI_ERROR (Status) && (Status != EFI_NOT_FOUND)) {
    LogLine ("SSE42HV-BOOTMENU: config: cannot keep the previous generation (%r)", Status);
    Status = ConfigDeleteFile (Root, MENU_CONFIG_PATH);
  }

  Status = ConfigRenameFile (Root, MENU_CONFIG_TMP, MENU_CONFIG_PATH);
  LogLine ("SSE42HV-BOOTMENU: config: move temp into place status=%r", Status);
  if (EFI_ERROR (Status)) {
    //
    // No rename at all: write the current name directly.  The temp file was
    // written and verified first, so this is the fallback path, and the
    // read-back below still proves the bytes that are now on the medium.
    //
    LogLine ("SSE42HV-BOOTMENU: config: rename into place failed (%r) - writing %s directly",
             Status, MENU_CONFIG_PATH);
    Status = ConfigWriteVerified (Root, MENU_CONFIG_PATH, Text, Length);
    LogLine ("SSE42HV-BOOTMENU: config: direct write status=%r", Status);
  }

  if (!EFI_ERROR (Status)) {
    //
    // The last proof: read the file under its final name and compare.  This is
    // what makes "saved" mean the medium holds these bytes.
    //
    Read   = sizeof (ReadBack);
    Status = ConfigReadFile (Root, MENU_CONFIG_PATH, (CHAR8 *)ReadBack, sizeof (ReadBack)) == 0
             ? EFI_DEVICE_ERROR
             : EFI_SUCCESS;
    if (EFI_ERROR (Status)) {
      LogLine ("SSE42HV-BOOTMENU: config: the saved file could not be read back");
    } else {
      Read = AsciiStrLen ((CHAR8 *)ReadBack);
      if ((Read != Length) || (CompareMem (ReadBack, Text, Length) != 0)) {
        LogLine (
          "SSE42HV-BOOTMENU: config: read-back mismatch (%d bytes on disk, %d written)",
          (UINT32)Read, (UINT32)Length
          );
        Status = EFI_DEVICE_ERROR;
      }
    }
  }

  if (!EFI_ERROR (Status)) {
    (VOID)ConfigDeleteFile (Root, MENU_CONFIG_OLD);
    (VOID)ConfigDeleteFile (Root, MENU_CONFIG_TMP);
    mConfigWritable = TRUE;
    mConfigLoaded   = TRUE;
    LogLine (
      "SSE42HV-BOOTMENU: config: saved %s (%d bytes: timeout=%d default=%s)",
      MENU_CONFIG_PATH,
      (UINT32)Length,
      (UINT32)mConfigTimeout,
      mConfigDefaultText
      );
  } else {
    mConfigWritable = FALSE;
    LogLine (
      "SSE42HV-BOOTMENU: config: save FAILED (%r) - settings apply to this session only",
      Status
      );
  }

  Root->Close (Root);
  *StatusOut = Status;
  return (BOOLEAN)!EFI_ERROR (Status);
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

  mGfxOwnedBySupport = (BOOLEAN)!Sse42HvBootGfxActive ();
  if (!mGfxOwnedBySupport || Sse42HvBootGfxBegin ()) {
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

    if (mGfxOwnedBySupport) {
      mGfxOwnedBySupport = FALSE;
      Sse42HvBootGfxEnd ();
      ClearScreenBoth ();
    }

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

    {
      CHAR8          Prefix[48];
      MENU_TEXT_RUN  Runs[5];
      UINTN          RunCount;

      AsciiSPrint (Prefix, sizeof (Prefix), "  Page %d of %d  -  ",
                   (UINT32)(Page + 1), (UINT32)Pages);
      Runs[0].Text      = Prefix;
      Runs[0].Attribute = MENU_TEXT_ATTR;
      Runs[1].Text      = "[Any key]";
      Runs[1].Attribute = MENU_KEY_ATTR;
      if (Page + 1 < Pages) {
        Runs[2].Text      = " Next page  -  ";
        Runs[2].Attribute = MENU_TEXT_ATTR;
        Runs[3].Text      = "[Esc]";
        Runs[3].Attribute = MENU_KEY_ATTR;
        Runs[4].Text      = " Back to menu";
        Runs[4].Attribute = MENU_TEXT_ATTR;
        RunCount          = ARRAY_SIZE (Runs);
      } else {
        Runs[2].Text      = " Back to menu";
        Runs[2].Attribute = MENU_TEXT_ATTR;
        RunCount          = 3;
      }

      ScreenRowRuns (ROW_SUPPORT, Runs, RunCount);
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

//
// ---------------------------------------------------------------------------
// Install / verify / repair screen, opened with A on the menu.
// ---------------------------------------------------------------------------
//
// Two facts shape this screen:
//
//   * it is the DESTRUCTIVE context of this application, so it is visually
//     distinct (a red header band in graphics mode, white-on-red rows in text
//     mode) and nothing is written without a typed confirmation that names the
//     disk, its size, the ESP and every byte range the operation writes;
//   * it must work on the target board, which is a legacy-BIOS machine whose
//     console is 80x25 text.  The screen is therefore a plain row model -
//     ASCII text plus a style per row - painted either into the 0xB8000 text
//     buffer or, when a graphics mode is up, as antialiased body text with
//     filled bands.
//
// The read-only scan runs when the screen opens and on R; V re-runs it and
// writes nothing; I and U are the only paths that write, and each asks for a
// word to be typed.
//
#define INSTALL_STYLE_NORMAL    0
#define INSTALL_STYLE_DIM       1
#define INSTALL_STYLE_HEADER    2
#define INSTALL_STYLE_WARN      3
#define INSTALL_STYLE_KEY       4
#define INSTALL_STYLE_SELECT    5
//
// The loudest row the screen model has: white on red in the 80x25 fallback, a
// full-width red band with white text in graphics mode.  It is reserved for
// HYPERVISOR BYPASSED - a state that must not read like "healthy" (normal) or
// like "missing" (warn, light red on black).
//
#define INSTALL_STYLE_ALERT     6

#define INSTALL_ROW_TABLE       4
#define INSTALL_ROW_TABLE_ROWS  8
#define INSTALL_ROW_FIRST_DETAIL 13

STATIC INSTALL_DISK  mInstallDisks[INSTALL_MAX_DISKS];
STATIC UINTN         mInstallCount;
STATIC UINTN         mInstallSelected;
STATIC CHAR8         mInstallText[MENU_ROWS][MENU_COLS + 1];
STATIC UINT8         mInstallStyle[MENU_ROWS];
STATIC BOOLEAN       mInstallWasGfx;

STATIC
VOID
InstallCentered (
  IN UINTN        Row,
  IN CONST CHAR8  *Text,
  IN UINT8        Style
  );

STATIC
VOID
LogInstallScreen (
  VOID
  );

/**
  Blank the row model.
**/
STATIC
VOID
InstallScreenReset (
  VOID
  )
{
  UINTN  Row;

  for (Row = 0; Row < MENU_ROWS; Row++) {
    SetMem (mInstallText[Row], MENU_COLS, ' ');
    mInstallText[Row][MENU_COLS] = '\0';
    mInstallStyle[Row] = INSTALL_STYLE_NORMAL;
  }
}

/**
  One row of the model.  Text longer than the screen is truncated here, not by
  the painter, so what COM1 shows is what the screen shows.
**/
STATIC
VOID
InstallLine (
  IN UINTN        Row,
  IN UINT8        Style,
  IN CONST CHAR8  *Format,
  ...
  )
{
  VA_LIST  Marker;
  UINTN    Length;

  if (Row >= MENU_ROWS) {
    return;
  }

  VA_START (Marker, Format);
  AsciiVSPrint (mInstallText[Row], MENU_COLS + 1, Format, Marker);
  VA_END (Marker);

  Length = 0;
  while ((mInstallText[Row][Length] != '\0') && (Length < MENU_COLS)) {
    Length++;
  }

  while (Length < MENU_COLS) {
    mInstallText[Row][Length++] = ' ';
  }

  mInstallText[Row][MENU_COLS] = '\0';
  mInstallStyle[Row] = Style;
}

/**
  Wrap Text into up to MaxRows rows starting at StartRow, on spaces where it
  can.  Returns the number of rows used.
**/
STATIC
UINTN
InstallWrap (
  IN CONST CHAR8  *Text,
  IN UINTN        StartRow,
  IN UINTN        MaxRows,
  IN UINT8        Style
  )
{
  CHAR8  Buffer[MENU_COLS + 1];
  UINTN  Used;
  UINTN  Length;
  UINTN  Break;

  Used = 0;
  while ((Used < MaxRows) && (*Text != '\0')) {
    Length = 0;
    while ((Text[Length] != '\0') && (Length < MENU_COLS - 4)) {
      Length++;
    }

    if (Text[Length] == '\0') {
      Break = Length;
    } else {
      Break = Length;
      while ((Break > 0) && (Text[Break] != ' ')) {
        Break--;
      }

      if (Break == 0) {
        Break = Length;
      }
    }

    CopyMem (Buffer, Text, Break);
    Buffer[Break] = '\0';
    InstallLine (StartRow + Used, Style, "%a", Buffer);
    Used++;

    Text += Break;
    while (*Text == ' ') {
      Text++;
    }
  }

  return Used;
}

/**
  Text-mode painter: the same per-row attribute map the rest of the menu uses,
  with white-on-red for the destructive header.
**/
STATIC
VOID
InstallPaintText (
  VOID
  )
{
  UINTN  Row;
  UINTN  Column;
  UINT8  Attr;
  UINTN  Foreground;
  UINTN  Background;

  for (Row = 0; Row < MENU_ROWS; Row++) {
    switch (mInstallStyle[Row]) {
      case INSTALL_STYLE_HEADER:
        Attr = 0x4F;                    // white on red
        Foreground = EFI_WHITE;
        Background = EFI_RED;
        break;
      case INSTALL_STYLE_WARN:
        Attr = 0x0C;                    // light red
        Foreground = EFI_LIGHTRED;
        Background = EFI_BLACK;
        break;
      case INSTALL_STYLE_ALERT:
        Attr = 0x4F;                    // white on red: the bypass band
        Foreground = EFI_WHITE;
        Background = EFI_RED;
        break;
      case INSTALL_STYLE_KEY:
        Attr = 0x1F;                    // white on blue
        Foreground = EFI_WHITE;
        Background = EFI_BLUE;
        break;
      case INSTALL_STYLE_SELECT:
        Attr = 0x70;                    // black on grey
        Foreground = EFI_BLACK;
        Background = EFI_LIGHTGRAY;
        break;
      case INSTALL_STYLE_DIM:
        Attr = 0x08;                    // dark grey
        Foreground = EFI_DARKGRAY;
        Background = EFI_BLACK;
        break;
      default:
        Attr = 0x07;                    // light grey
        Foreground = EFI_LIGHTGRAY;
        Background = EFI_BLACK;
        break;
    }

    VgaTextOutAttr (Row, mInstallText[Row], Attr);

    if (mConOutUsable) {
      for (Column = 0; Column < MENU_COLS; Column++) {
        if (mInstallText[Row][Column] != ' ') {
          mWide[Column] = (CHAR16)mInstallText[Row][Column];
        } else {
          mWide[Column] = L' ';
        }
      }

      mWide[MENU_COLS] = L'\0';
      mConOut->SetAttribute (mConOut, EFI_TEXT_ATTR (Foreground, Background));
      mConOut->SetCursorPosition (mConOut, 0, Row);
      mConOut->OutputString (mConOut, mWide);
      mConOut->SetAttribute (mConOut, EFI_TEXT_ATTR (EFI_LIGHTGRAY, EFI_BLACK));
    }
  }
}

/**
  Graphics painter: the same rows, as body text with filled bands.  The header
  is a red band across the full width, the selected disk a blue band, and the
  keys row a blue band - the "different header colour" of the destructive
  context, expressed in the mode the menu is actually in.
**/
STATIC
VOID
InstallPaintGfx (
  VOID
  )
{
  UINT32  Scale;
  UINT32  Line;
  UINT32  Width;
  UINT32  Height;
  UINT32  Row;
  UINT32  Top;
  UINT32  Y;
  UINT32  Rgb;

  Scale  = BootMenuBodyScale ();
  Line   = Sse42HvBootGfxLineHeight (SSE42HV_BOOT_FACE_BODY, Scale);
  Width  = Sse42HvBootGfxWidth ();
  Height = Sse42HvBootGfxHeight ();
  if (Line < 8) {
    Line = 8;
  }

  Top = 6;
  if ((Top + MENU_ROWS * Line) > Height) {
    Line = (Height - Top) / MENU_ROWS;
    if (Line < 8) {
      Line = 8;
    }
  }

  Sse42HvBootGfxClear (0x000000);
  Sse42HvBootGfxFill (0, 0, Width, 2 * Line + Top, 0x8B1A1A);

  for (Row = 0; Row < MENU_ROWS; Row++) {
    Y = Top + Row * Line;
    if ((Y + Line) > Height) {
      break;
    }

    switch (mInstallStyle[Row]) {
      case INSTALL_STYLE_HEADER:
        Rgb = 0xFFFFFF;
        break;
      case INSTALL_STYLE_WARN:
        Rgb = 0xFF6060;
        break;
      case INSTALL_STYLE_ALERT:
        //
        // The bypass band: the same red as the destructive header, with white
        // text, drawn across the whole line so it cannot be read as an
        // ordinary detail row.
        //
        Sse42HvBootGfxFill (0, (Y > 0) ? (Y - 1) : 0, Width, Line, 0x8B1A1A);
        Rgb = 0xFFFFFF;
        break;
      case INSTALL_STYLE_DIM:
        Rgb = 0x8A93A6;
        break;
      case INSTALL_STYLE_SELECT:
        Sse42HvBootGfxFill (0, (Y > 0) ? (Y - 1) : 0, Width, Line, 0x1E3A5F);
        Rgb = 0xFFFFFF;
        break;
      case INSTALL_STYLE_KEY:
        Sse42HvBootGfxFill (0, (Y > 0) ? (Y - 1) : 0, Width, Line, 0x0000A0);
        Rgb = 0xFFFFFF;
        break;
      default:
        Rgb = 0xC8D0E0;
        break;
    }

    //
    // Draw the row when it holds anything but blanks.  Testing only the FIRST
    // character skips every indented line - and almost every [D] line starts
    // with two spaces ("  VERDICT: ...", "  d80 ..."), so the graphics page
    // showed its unindented headings with empty bodies.  The text painter
    // (InstallPaintText) has no such test, which is why the same rows were
    // complete on the 80x25 console.
    //
    {
      BOOLEAN  Blank;
      UINTN    Column;

      Blank = TRUE;
      for (Column = 0; Column < MENU_COLS; Column++) {
        if (mInstallText[Row][Column] != ' ') {
          Blank = FALSE;
          break;
        }
      }

      if (!Blank) {
        Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_BODY, Scale, 8, Y, mInstallText[Row], Rgb);
      }
    }
  }

  Sse42HvBootGfxPresent ();
}

STATIC
VOID
InstallPaint (
  VOID
  )
{
  if (Sse42HvBootGfxActive ()) {
    InstallPaintGfx ();
  } else {
    InstallPaintText ();
  }
}

/**
  The disk table and the selected disk's detail.
**/
STATIC
VOID
InstallBuildScreen (
  VOID
  )
{
  UINTN          Row;
  INSTALL_DISK   *Disk;
  CHAR8          Name[24];
  CHAR8          Summary[INSTALL_DETAIL_CHARS];

  InstallScreenReset ();

  InstallLine (0, INSTALL_STYLE_HEADER,
               "Sse42Hv INSTALL - this screen WRITES to a disk's boot area");
  InstallLine (1, INSTALL_STYLE_HEADER,
               "Nothing is written until a disk is selected and a word is typed.");
  InstallLine (2, INSTALL_STYLE_DIM,
               "Writes: 446 bytes at LBA 0, the ESP boot sector, four files. Never a partition table.");
  InstallLine (3, INSTALL_STYLE_NORMAL,
               "  #  disk                    table   ESP    stage1   files  verdict");

  for (Row = 0; Row < INSTALL_ROW_TABLE_ROWS; Row++) {
    if (Row >= mInstallCount) {
      InstallLine (INSTALL_ROW_TABLE + Row, INSTALL_STYLE_DIM, "");
      continue;
    }

    Disk = &mInstallDisks[Row];
    AsciiSPrint (Name, sizeof (Name), "%ld GiB %a", Disk->Bytes >> 30,
                 Disk->ReadOnly ? "ro" : "rw");

    InstallLine (
      INSTALL_ROW_TABLE + Row,
      (Row == mInstallSelected) ? INSTALL_STYLE_SELECT : INSTALL_STYLE_NORMAL,
      "  %a %-2d %-23a %-7a %-6a %-8a %-6a %a",
      (Row == mInstallSelected) ? ">" : " ",
      (UINT32)Row,
      Name,
      Disk->GptValid ? "GPT" : (Disk->LegacyMbr ? "MBR" : (Disk->HybridMbr ? "hybrid" : "?")),
      Disk->EspCount ? "yes" : "no",
      Disk->Stage1Present ? "present" : ((Disk->MbrKind == InstallMbrForeign) ? "other" : "absent"),
      Disk->FilesPresent
      ? (Disk->FilesDiffer ? "differ" : (Disk->ContentsCompared ? "match" : "yes"))
      : "no",
      InstallVerdictShortName (Disk->Verdict)
      );
  }

  if ((mInstallCount == 0) || (mInstallSelected >= mInstallCount)) {
    InstallLine (INSTALL_ROW_FIRST_DETAIL, INSTALL_STYLE_WARN,
                 "  No installable block device was found.");
    InstallLine (INSTALL_ROW_FIRST_DETAIL + 1, INSTALL_STYLE_DIM, "");
    InstallLine (INSTALL_ROW_FIRST_DETAIL + 2, INSTALL_STYLE_DIM, "");
    InstallLine (INSTALL_ROW_FIRST_DETAIL + 3, INSTALL_STYLE_DIM, "");
    InstallLine (INSTALL_ROW_FIRST_DETAIL + 4, INSTALL_STYLE_DIM, "");
    InstallLine (INSTALL_ROW_FIRST_DETAIL + 5, INSTALL_STYLE_DIM, "");
  } else {
    Disk = &mInstallDisks[mInstallSelected];

    InstallLine (INSTALL_ROW_FIRST_DETAIL, INSTALL_STYLE_NORMAL,
                 "  Selected : %s", Disk->Name);
    InstallLine (INSTALL_ROW_FIRST_DETAIL + 1, INSTALL_STYLE_DIM,
                 "  Path     : %s", Disk->PathText);

    if (Disk->EspCount > 0) {
      InstallLine (INSTALL_ROW_FIRST_DETAIL + 2, INSTALL_STYLE_NORMAL,
                   "  Table    : %a, %d partitions, ESP is partition %d at LBA %ld..%ld",
                   Disk->GptValid ? "GPT" : "?",
                   (UINT32)Disk->PartitionCount,
                   (UINT32)Disk->EspPartitionNumber,
                   Disk->EspFirstLba,
                   Disk->EspLastLba);
      InstallLine (INSTALL_ROW_FIRST_DETAIL + 3, INSTALL_STYLE_NORMAL,
                   "  ESP      : %a, %d B/cluster, %ld KiB free, root window %d/%d entries",
                   Disk->EspFat32 ? "FAT32" : "not FAT32",
                   (UINT32)Disk->EspClusterBytes,
                   Disk->EspFreeKnown ? (UINT64)(Disk->EspFreeBytes >> 10) : (UINT64)0,
                   (UINT32)Disk->EspRootUsed,
                   (UINT32)Disk->EspRootSlots);
    } else {
      InstallLine (INSTALL_ROW_FIRST_DETAIL + 2, INSTALL_STYLE_NORMAL,
                   "  Table    : %a, %d partitions, no ESP",
                   Disk->GptValid ? "GPT" : (Disk->LegacyMbr ? "MBR" : "?"),
                   (UINT32)Disk->PartitionCount);
      InstallLine (INSTALL_ROW_FIRST_DETAIL + 3, INSTALL_STYLE_DIM, "");
    }

    if (Disk->Stage1Present && Disk->FilesPresent) {
      if (Disk->FilesDiffer) {
        InstallLine (INSTALL_ROW_FIRST_DETAIL + 4, INSTALL_STYLE_WARN,
                     "  State    : stage1 ok, files DIFFER (loader %a, NV %a, driver %a, menu %a)",
                     Disk->LoaderOk ? "ok" : "diff",
                     Disk->NvStoreOk ? "ok" : "size",
                     Disk->DriverOk ? "ok" : "diff",
                     Disk->MenuOk ? "ok" : "diff");
      } else if (Disk->ContentsCompared) {
        InstallLine (INSTALL_ROW_FIRST_DETAIL + 4, INSTALL_STYLE_NORMAL,
                     "  State    : stage1 ok, files match (loader ok, NV ok, driver ok, menu ok)");
      } else {
        InstallLine (INSTALL_ROW_FIRST_DETAIL + 4, INSTALL_STYLE_WARN,
                     "  State    : stage1 ok, files present (contents not compared)");
      }
    } else {
      InstallLine (INSTALL_ROW_FIRST_DETAIL + 4, INSTALL_STYLE_NORMAL,
                   "  State    : stage1 %a, files %a",
                   Disk->Stage1Present ? "present" : "absent",
                   Disk->FilesPresent ? "present" : "incomplete");
    }

    InstallLine (INSTALL_ROW_FIRST_DETAIL + 5, INSTALL_STYLE_NORMAL,
                 "  UEFI     : %a",
                 Disk->UefiBootable
                 ? "yes (ESP loader present)"
                 : ((Disk->EspVolumeHandle != NULL)
                    ? "no (no \\EFI\\BOOT\\BOOTX64.EFI)"
                    : "no (no ESP)"));

    InstallVerdictSummary (Disk, Summary, sizeof (Summary));
    InstallLine (
      INSTALL_ROW_FIRST_DETAIL + 6,
      (Disk->Verdict == InstallVerdictHypervisorBypassed) ? INSTALL_STYLE_ALERT : INSTALL_STYLE_NORMAL,
      "  Verdict  : %a",
      (Disk->Verdict == InstallVerdictHypervisorBypassed)
      ? "HYPERVISOR BYPASSED"
      : Summary
      );

    if (Disk->Verdict == InstallVerdictHypervisorBypassed) {
      //
      // The verdict name alone is not the sentence the user asked for, and the
      // fixed row width would truncate it.  Wrap the full verdict - the file,
      // the mismatch, the consequence, the repair - over the two detail rows
      // below it, in the alert style.
      //
      InstallWrap (Summary, INSTALL_ROW_FIRST_DETAIL + 7, 2, INSTALL_STYLE_ALERT);
    } else if (Disk->Reason[0] != '\0') {
      InstallWrap (Disk->Reason, INSTALL_ROW_FIRST_DETAIL + 7, 2, INSTALL_STYLE_WARN);
    } else {
      InstallLine (INSTALL_ROW_FIRST_DETAIL + 7, INSTALL_STYLE_DIM, "");
      InstallLine (INSTALL_ROW_FIRST_DETAIL + 8, INSTALL_STYLE_DIM, "");
    }
  }

  InstallLine (22, INSTALL_STYLE_KEY,
               "  [Up/Down] select   [V] verify only   [I] install/repair   [U] uninstall   [R] re-walk   [Esc] back");
  InstallLine (23, INSTALL_STYLE_DIM,
               "  Reading a disk is safe. Installing writes 446 B at LBA 0, the ESP boot sector and the four files.");
  InstallCentered (24, SSE42HV_COPYRIGHT_LINE, INSTALL_STYLE_DIM);

  LogInstallScreen ();
}

/**
  Write the model to COM1, so a capture contains exactly what the operator saw.
**/
STATIC
VOID
LogInstallScreen (
  VOID
  )
{
  UINTN  Row;

  for (Row = 0; Row < MENU_ROWS; Row++) {
    UINTN  Length;

    Length = 0;
    while ((mInstallText[Row][Length] != '\0') && (Length < MENU_COLS)) {
      Length++;
    }

    while ((Length > 0) && (mInstallText[Row][Length - 1] == ' ')) {
      Length--;
    }

    if (Length == 0) {
      continue;
    }

    mLine[Length] = '\0';
    CopyMem (mLine, mInstallText[Row], Length);
    mLine[Length] = '\0';
    LogLine ("SSE42HV-INSTALL: | %a", mLine);
  }
}

/**
  A centred row in the model.
**/
STATIC
VOID
InstallCentered (
  IN UINTN        Row,
  IN CONST CHAR8  *Text,
  IN UINT8        Style
  )
{
  UINTN  Length;
  UINTN  Pad;
  UINTN  Index;

  Length = 0;
  while ((Text[Length] != '\0') && (Length < MENU_COLS)) {
    Length++;
  }

  Pad = (MENU_COLS - Length) / 2u;
  for (Index = 0; Index < MENU_COLS; Index++) {
    mLine[Index] = ' ';
  }

  for (Index = 0; Index < Length; Index++) {
    mLine[Pad + Index] = Text[Index];
  }

  InstallLine (Row, Style, "%a", mLine);
}

/**
  The confirmation screen: name the disk, its size, the ESP and EVERY byte range
  the operation writes.  The word to type is the only way past it.
**/
STATIC
VOID
InstallBuildConfirm (
  IN BOOLEAN  Uninstall
  )
{
  INSTALL_DISK  *Disk;
  CHAR8         Sha[17];
  UINT64        Size;

  InstallScreenReset ();

  if (Uninstall) {
    InstallLine (0, INSTALL_STYLE_HEADER,
                 "CONFIRM UNINSTALL - restore the backed-up bytes and files");
    InstallLine (1, INSTALL_STYLE_HEADER,
                 "This writes to the disk below.  Nothing else is touched.");
  } else {
    InstallLine (0, INSTALL_STYLE_HEADER,
                 "CONFIRM INSTALL - this is the destructive path");
    InstallLine (1, INSTALL_STYLE_HEADER,
                 "This writes to the disk below.  Nothing else is touched.");
  }

  if (mInstallSelected >= mInstallCount) {
    InstallLine (3, INSTALL_STYLE_WARN, "  No disk selected.");
    return;
  }

  Disk = &mInstallDisks[mInstallSelected];

  InstallLine (3, INSTALL_STYLE_NORMAL, "  Disk     : %s", Disk->Name);
  InstallLine (4, INSTALL_STYLE_NORMAL, "  Path     : %s", Disk->PathText);
  InstallLine (5, INSTALL_STYLE_NORMAL,
               "  Table    : %a, %d partitions, ESP partition %d at LBA %ld..%ld",
               Disk->GptValid ? "GPT" : "?",
               (UINT32)Disk->PartitionCount,
               (UINT32)Disk->EspPartitionNumber,
               Disk->EspFirstLba,
               Disk->EspLastLba);
  InstallLine (6, INSTALL_STYLE_NORMAL,
               "  ESP      : %a %d B/cluster, %ld KiB free",
               Disk->EspFat32 ? "FAT32" : "not FAT32",
               (UINT32)Disk->EspClusterBytes,
               Disk->EspFreeKnown ? (UINT64)(Disk->EspFreeBytes >> 10) : (UINT64)0);

  InstallLine (7, INSTALL_STYLE_WARN, "  Bytes this operation writes:");

  if (Uninstall) {
    InstallLine (8, INSTALL_STYLE_NORMAL,
                 "    LBA 0, bytes 0..445      446 B  restored from \\SSE42HV\\backup\\sector0-33.bin");
    InstallLine (9, INSTALL_STYLE_NORMAL,
                 "    LBA %ld, sector 0       512 B  the ESP's original boot sector", Disk->EspFirstLba);
    InstallLine (10, INSTALL_STYLE_NORMAL,
                 "    \\EFI\\BOOT\\BOOTX64.EFI        the file that was there before the install");
    InstallLine (11, INSTALL_STYLE_NORMAL,
                 "    \\Sse42HvDxe.efi             the file that was there before the install");
    InstallLine (12, INSTALL_STYLE_DIM,
                 "    (files are restored only when a backup of them exists)");
  } else {
    CopyMem (Sha, InstallStage1Sha (), 16);
    Sha[16] = '\0';
    InstallLine (8, INSTALL_STYLE_NORMAL,
                 "    LBA 0, bytes 0..445      446 B  stage 1 (sha256 %a...)", Sha);
    InstallLine (9, INSTALL_STYLE_NORMAL,
                 "    LBA %ld, sector 0       512 B  DUET bs32 boot sector + this ESP's BPB",
                 Disk->EspFirstLba);
    Size = InstallSourceFileSize (Disk, 1);
    InstallLine (10, INSTALL_STYLE_NORMAL,
                 "    \\EFILDR20            %8ld B  the loader (replaced if different)", Size);
    Size = InstallSourceFileSize (Disk, 0);
    InstallLine (11, INSTALL_STYLE_NORMAL,
                 "    \\EFIVAR.BIN          %8ld B  NV store (created only if absent)", Size);
    Size = InstallSourceFileSize (Disk, 2);
    InstallLine (12, INSTALL_STYLE_NORMAL,
                 "    \\Sse42HvDxe.efi      %8ld B  the hypervisor (replaced if different)", Size);
    Size = InstallSourceFileSize (Disk, 3);
    InstallLine (13, INSTALL_STYLE_NORMAL,
                 "    \\EFI\\BOOT\\BOOTX64.EFI %7ld B  the boot manager (replaced if different)", Size);
    InstallLine (14, INSTALL_STYLE_NORMAL,
                 "    \\SSE42HV\\backup\\       %8d B  first 34 sectors + the ESP boot sector",
                 (UINT32)(INSTALL_BACKUP_BYTES + INSTALL_SECTOR));
  }

  InstallLine (16, INSTALL_STYLE_DIM,
               "  NOT written: bytes 446..509 (partition table), 510..511 (0x55AA), any");
  InstallLine (17, INSTALL_STYLE_DIM,
               "  partition's size, type or contents, and any file system structure.");

  if (!Uninstall && (Disk->BitLocker || Disk->HybridMbr || Disk->DynamicDisk)) {
    InstallLine (18, INSTALL_STYLE_WARN, "  WARNING: %a", Disk->Reason);
  } else {
    InstallLine (18, INSTALL_STYLE_DIM, "");
  }

  InstallLine (20, INSTALL_STYLE_KEY,
               "  Type %a and press Enter to proceed.   [Esc] cancels.",
               Uninstall ? "UNINSTALL" : "INSTALL");
  InstallLine (21, INSTALL_STYLE_WARN, "  > ");
  InstallLine (22, INSTALL_STYLE_DIM, "");
  InstallLine (23, INSTALL_STYLE_DIM, "");
  InstallCentered (24, SSE42HV_COPYRIGHT_LINE, INSTALL_STYLE_DIM);

  LogInstallScreen ();
}

/**
  The result screen.
**/
STATIC
VOID
InstallBuildResult (
  IN BOOLEAN              Ok,
  IN CONST CHAR8          *Title,
  IN CONST INSTALL_RESULT *Result,
  IN INSTALL_DISK         *Disk
  )
{
  CHAR8  Summary[INSTALL_DETAIL_CHARS];

  InstallScreenReset ();

  InstallLine (0, INSTALL_STYLE_HEADER, "%a", Title);
  InstallLine (1, INSTALL_STYLE_HEADER,
               "%a", Ok ? "SUCCEEDED - every write was read back and compared" : "FAILED - see the detail below");
  InstallLine (3, INSTALL_STYLE_NORMAL, "  Disk  : %s", Disk->Name);
  InstallLine (4, INSTALL_STYLE_NORMAL,
               "  Result: %a", Result->Detail);
  InstallVerdictSummary (Disk, Summary, sizeof (Summary));
  InstallLine (
    6,
    (Disk->Verdict == InstallVerdictHypervisorBypassed) ? INSTALL_STYLE_ALERT : INSTALL_STYLE_NORMAL,
    "  Verdict now: %a",
    (Disk->Verdict == InstallVerdictHypervisorBypassed)
    ? "HYPERVISOR BYPASSED"
    : Summary
    );
  if (Disk->Verdict == InstallVerdictHypervisorBypassed) {
    InstallWrap (Summary, 7, 2, INSTALL_STYLE_ALERT);
  } else if (Disk->Reason[0] != '\0') {
    InstallWrap (Disk->Reason, 7, 2, INSTALL_STYLE_DIM);
  }

  InstallLine (9, INSTALL_STYLE_NORMAL,
               "  UEFI bootable: %a",
               Disk->UefiBootable
               ? "yes (ESP loader present)"
               : ((Disk->EspVolumeHandle != NULL)
                  ? "no (no \\EFI\\BOOT\\BOOTX64.EFI)"
                  : "no (no ESP)"));

  InstallLine (10, INSTALL_STYLE_NORMAL,
               "  stage1 %a   ESP boot sector %a   files written %d   unchanged %d   backup %a",
               Result->Stage1Written ? "written" : "not written",
               Result->VbrWritten ? "written" : "not written",
               (UINT32)Result->FilesWritten,
               (UINT32)Result->FilesUnchanged,
               Result->BackupWritten ? "written" : "kept");
  InstallLine (11, INSTALL_STYLE_NORMAL,
               "  verified %a   restored MBR %a   restored boot sector %a   restored files %d",
               Result->Verified ? "yes" : "no",
               Result->RestoredMbr ? "yes" : "no",
               Result->RestoredVbr ? "yes" : "no",
               (UINT32)Result->FilesRestored);

  InstallLine (21, INSTALL_STYLE_KEY, "  [Any key] back to the disk table");
  InstallLine (22, INSTALL_STYLE_DIM,
               "  A boot of this disk now runs: stage 1 -> ESP VBR -> \\EFILDR20 -> DUET ->");
  InstallLine (23, INSTALL_STYLE_DIM,
               "  \\EFI\\BOOT\\BOOTX64.EFI -> \\Sse42HvDxe.efi -> the loader you select.");
  InstallCentered (24, SSE42HV_COPYRIGHT_LINE, INSTALL_STYLE_DIM);

  LogInstallScreen ();
}

/**
  Read a word from the keyboard and compare it (case-insensitively) with Word.
  Enter accepts, Esc cancels, backspace edits.  The typed text is echoed on the
  row the caller left the cursor line on.
**/
STATIC
BOOLEAN
InstallAskWord (
  IN CONST CHAR16  *Word
  )
{
  EFI_INPUT_KEY  Key;
  CHAR16         Typed[16];
  UINTN          Length;
  UINTN          Index;
  BOOLEAN        Got;

  Length = 0;
  Typed[0] = L'\0';

  for ( ; ; ) {
    do {
      Got = WaitForKey (250, &Key);
    } while (!Got);

    if (Key.ScanCode == SCAN_ESC) {
      LogLine ("SSE42HV-INSTALL: confirmation cancelled");
      return FALSE;
    }

    if (Key.UnicodeChar == CHAR_CARRIAGE_RETURN) {
      Typed[Length] = L'\0';
      for (Index = 0; Index < Length; Index++) {
        if ((Typed[Index] >= L'a') && (Typed[Index] <= L'z')) {
          Typed[Index] = (CHAR16)(Typed[Index] - L'a' + L'A');
        }
      }

      if (StrCmp (Typed, Word) == 0) {
        LogLine ("SSE42HV-INSTALL: confirmation accepted (%s)", Word);
        return TRUE;
      }

      LogLine ("SSE42HV-INSTALL: confirmation word did not match");
      InstallLine (21, INSTALL_STYLE_WARN, "  > (did not match - type it again, Esc cancels)");
      InstallPaint ();
      Length = 0;
      continue;
    }

    if (Key.ScanCode == SCAN_DELETE) {
      if (Length > 0) {
        Length--;
      }
    } else if ((Key.UnicodeChar >= 0x20) && (Key.UnicodeChar < 0x7F) && (Length + 1 < ARRAY_SIZE (Typed))) {
      Typed[Length++] = Key.UnicodeChar;
    } else {
      continue;
    }

    Typed[Length] = L'\0';
    {
      CHAR8  Echo[24];
      UINTN  Cell;

      for (Cell = 0; (Cell < Length) && (Cell + 1 < sizeof (Echo)); Cell++) {
        Echo[Cell] = (CHAR8)Typed[Cell];
      }

      Echo[Cell] = '\0';
      InstallLine (21, INSTALL_STYLE_WARN, "  > %a", Echo);
      InstallPaint ();
    }
  }
}

/**
  Run one operation and show its result.  Only I and U reach this.
**/
STATIC
VOID
InstallRunOperation (
  IN BOOLEAN  Uninstall
  )
{
  INSTALL_RESULT  Result;
  INSTALL_DISK    *Disk;
  EFI_STATUS      Status;

  Disk = &mInstallDisks[mInstallSelected];

  if (Uninstall) {
    LogLine ("SSE42HV-INSTALL: uninstall begin disk=%d", (UINT32)mInstallSelected);
    Status = InstallUninstall (Disk, &Result);
    LogLine ("SSE42HV-INSTALL: uninstall status=%r verified=%d detail=%a",
             Status, Result.Verified, Result.Detail);
    InstallBuildResult (!EFI_ERROR (Status), "UNINSTALL", &Result, Disk);
  } else {
    LogLine ("SSE42HV-INSTALL: install begin disk=%d", (UINT32)mInstallSelected);
    Status = InstallApply (Disk, &Result);
    LogLine ("SSE42HV-INSTALL: install status=%r verified=%d detail=%a",
             Status, Result.Verified, Result.Detail);
    InstallBuildResult (!EFI_ERROR (Status), "INSTALL / REPAIR", &Result, Disk);
  }

  InstallPaint ();
}

/**
  The install screen.  A on the menu opens it; Esc returns to the menu.

  The screen leaves the graphics mode while it is open (its rows are painted
  either way) and re-enters it on the way back, so a text-only board and a
  graphical one see the same information.
**/
STATIC
VOID
ShowInstall (
  VOID
  )
{
  EFI_INPUT_KEY  Key;
  BOOLEAN        Got;
  BOOLEAN        Leave;
  BOOLEAN        Busy;
  UINTN          Index;
  CHAR8          Buffer[INSTALL_DETAIL_CHARS];

  mInstallWasGfx = Sse42HvBootGfxActive ();
  if (mInstallWasGfx) {
    Sse42HvBootGfxEnd ();
    ClearScreenBoth ();
  }

  InstallSetSelfVolume ((mSelfImage != NULL) ? mSelfImage->DeviceHandle : NULL);

  LogLine ("SSE42HV-INSTALL: begin (read-only scan)");
  InstallScan (mInstallDisks, INSTALL_MAX_DISKS, &mInstallCount);
  for (Index = 0; Index < mInstallCount; Index++) {
    InstallDescribe (&mInstallDisks[Index], Index, Buffer, sizeof (Buffer));
    LogLine ("SSE42HV-INSTALL: scan %a", Buffer);
  }

  LogLine ("SSE42HV-INSTALL: disks=%d", (UINT32)mInstallCount);
  mInstallSelected = 0;
  InstallBuildScreen ();
  InstallPaint ();

  Leave = FALSE;
  Busy  = FALSE;
  while (!Leave) {
    do {
      Got = WaitForKey (250, &Key);
    } while (!Got && !Leave);

    if (!Got) {
      continue;
    }

    if (Key.ScanCode == SCAN_ESC) {
      Leave = TRUE;
      continue;
    }

    if ((Key.UnicodeChar == L'r') || (Key.UnicodeChar == L'R')) {
      LogLine ("SSE42HV-INSTALL: rescan");
      //
      // The same deep rescan the menu's R does, because this screen's scan also
      // reads file systems through EnhancedFatDxe: a backing-file swap made
      // while this screen is up would otherwise be analysed against the cached
      // root directory.  Every file the scan opens is closed before it returns,
      // so the volumes are idle here.
      //
      RescanDevicesAndVolumes ();
      InstallScan (mInstallDisks, INSTALL_MAX_DISKS, &mInstallCount);
      if (mInstallSelected >= mInstallCount) {
        mInstallSelected = 0;
      }

      InstallBuildScreen ();
      InstallPaint ();
      continue;
    }

    if ((Key.ScanCode == SCAN_UP) || (Key.ScanCode == SCAN_PAGE_UP)) {
      if ((mInstallCount > 0) && (mInstallSelected > 0)) {
        mInstallSelected--;
        InstallBuildScreen ();
        InstallPaint ();
      }

      continue;
    }

    if ((Key.ScanCode == SCAN_DOWN) || (Key.ScanCode == SCAN_PAGE_DOWN)) {
      if ((mInstallCount > 0) && (mInstallSelected + 1 < mInstallCount)) {
        mInstallSelected++;
        InstallBuildScreen ();
        InstallPaint ();
      }

      continue;
    }

    if ((Key.UnicodeChar == L'v') || (Key.UnicodeChar == L'V')) {
      INSTALL_RESULT  Result;

      if (mInstallSelected >= mInstallCount) {
        continue;
      }

      LogLine ("SSE42HV-INSTALL: verify-only disk=%d", (UINT32)mInstallSelected);
      InstallVerifyOnly (&mInstallDisks[mInstallSelected], &Result);
      LogLine ("SSE42HV-INSTALL: verify-only verdict=%a%a%a",
               InstallVerdictName (mInstallDisks[mInstallSelected].Verdict),
               (mInstallDisks[mInstallSelected].Reason[0] != '\0') ? " - " : "",
               mInstallDisks[mInstallSelected].Reason);
      LogLine ("SSE42HV-INSTALL: verify-only contents bytes=%ld tsc=%ld ms=%u compared=%d differ=%d uefi=%d",
               Result.CompareBytes, Result.VerifyTsc, Result.VerifyMs,
               mInstallDisks[mInstallSelected].ContentsCompared,
               mInstallDisks[mInstallSelected].FilesDiffer,
               mInstallDisks[mInstallSelected].UefiBootable);
      InstallBuildResult (Result.Verified, "VERIFY ONLY (no write was performed)",
                          &Result, &mInstallDisks[mInstallSelected]);
      InstallPaint ();
      continue;
    }

    if (((Key.UnicodeChar == L'i') || (Key.UnicodeChar == L'I')) && !Busy) {
      if (mInstallSelected >= mInstallCount) {
        continue;
      }

      if (mInstallDisks[mInstallSelected].Verdict == InstallVerdictNotInstallable) {
        LogLine ("SSE42HV-INSTALL: install refused - %a", mInstallDisks[mInstallSelected].Reason);
        InstallLine (20, INSTALL_STYLE_WARN, "  Refused: %a", "this disk is not installable");
        InstallWrap (mInstallDisks[mInstallSelected].Reason, 21, 2, INSTALL_STYLE_WARN);
        InstallPaint ();
        continue;
      }

      InstallBuildConfirm (FALSE);
      InstallPaint ();
      if (InstallAskWord (L"INSTALL")) {
        Busy = TRUE;
        InstallRunOperation (FALSE);
        Busy = FALSE;
      } else {
        InstallBuildScreen ();
        InstallPaint ();
      }

      continue;
    }

    if (((Key.UnicodeChar == L'u') || (Key.UnicodeChar == L'U')) && !Busy) {
      if (mInstallSelected >= mInstallCount) {
        continue;
      }

      InstallBuildConfirm (TRUE);
      InstallPaint ();
      if (InstallAskWord (L"UNINSTALL")) {
        Busy = TRUE;
        InstallRunOperation (TRUE);
        Busy = FALSE;
      } else {
        InstallBuildScreen ();
        InstallPaint ();
      }

      continue;
    }

    //
    // Any other key on a result screen (or anywhere) returns to the table: the
    // screen never traps the operator in a sub-page.
    //
    if (mInstallSelected < mInstallCount) {
      InstallBuildScreen ();
      InstallPaint ();
    }
  }

  LogLine ("SSE42HV-INSTALL: end");

  if (mInstallWasGfx) {
    if (!Sse42HvBootGfxBegin ()) {
      ClearScreenBoth ();
    }
  }
}

//
// ---------------------------------------------------------------------------
// Settings screen (C on the menu).  It reuses the install screen's row model
// and painters, because that is the one screen model this application has for
// "a page of rows with a style per row" in both graphics and 80x25 modes.
// ---------------------------------------------------------------------------
//

#define SETTINGS_ROW_TIMEOUT  4
#define SETTINGS_ROW_DEFAULT  5
#define SETTINGS_ROW_STATUS   9
#define SETTINGS_ROW_KEYS     22

STATIC UINTN   mSettingsSelected;
STATIC BOOLEAN mSettingsTyping;
STATIC CHAR8   mSettingsStatus[128];
STATIC UINT8   mSettingsStatusStyle;

/**
  Keep the text and the resolved number of DefaultEntry in step.  The text is
  what the file stores, so editing the value turns a hand-written label into
  the number it resolves to - visible and predictable.
**/
STATIC
VOID
SettingsSyncDefaultText (
  VOID
  )
{
  if (mConfigDefaultIndex == 0) {
    mConfigDefaultIndex = 1;
  }

  UnicodeSPrint (mConfigDefaultText, sizeof (mConfigDefaultText), L"%d",
                 (UINT32)mConfigDefaultIndex);
}

/**
  The row model of the settings page.
**/
STATIC
VOID
SettingsBuildScreen (
  VOID
  )
{
  CHAR8  DefaultLine[64];
  UINTN  DefaultNumber;

  InstallScreenReset ();

  InstallLine (0, INSTALL_STYLE_HEADER,
               "Sse42Hv SETTINGS - stored on the boot medium, not in NVRAM");
  InstallLine (1, INSTALL_STYLE_DIM,
               "  File: %a on volume %s", "\\SSE42HV\\BOOTMENU.CFG", mSelfVolumeLabel);
  InstallLine (2, INSTALL_STYLE_DIM,
               "  It survives reboots, and a stick and an installed disk each have their own copy.");
  InstallLine (3, INSTALL_STYLE_NORMAL,
               "  #  setting                 value");

  InstallLine (
    SETTINGS_ROW_TIMEOUT,
    (mSettingsSelected == 0) ? INSTALL_STYLE_SELECT : INSTALL_STYLE_NORMAL,
    "  %a  Timeout (seconds)       %-4d %a",
    (mSettingsSelected == 0) ? ">" : " ",
    (UINT32)mConfigTimeout,
    (mConfigTimeout == 0) ? "wait for a key" : "before the default entry boots"
    );

  if (mConfigDefaultIndex == 0) {
    ConfigResolveDefault ();
  }

  DefaultNumber = mConfigDefaultIndex;
  if (DefaultNumber == 0) {
    DefaultNumber = 1;
  }

  if ((DefaultNumber <= mEntryCount) && (mEntryCount != 0)) {
    AsciiSPrint (DefaultLine, sizeof (DefaultLine), "entry %d: %s",
                 (UINT32)DefaultNumber, mEntries[DefaultNumber - 1].Volume);
  } else {
    AsciiSPrint (DefaultLine, sizeof (DefaultLine), "%s", "no entries");
  }

  InstallLine (
    SETTINGS_ROW_DEFAULT,
    (mSettingsSelected == 1) ? INSTALL_STYLE_SELECT : INSTALL_STYLE_NORMAL,
    "  %a  Default entry (%s)  %-4d %a",
    (mSettingsSelected == 1) ? ">" : " ",
    mConfigDefaultText,
    (UINT32)DefaultNumber,
    DefaultLine
    );

  InstallLine (7, INSTALL_STYLE_DIM, "");

  InstallLine (SETTINGS_ROW_STATUS, mSettingsStatusStyle, "  %a", mSettingsStatus);

  InstallLine (11, INSTALL_STYLE_DIM,
               "  The menu's timeout boots the default entry.  A value that matches no entry falls");
  InstallLine (12, INSTALL_STYLE_DIM,
               "  back to entry 1 and is logged; a bad file falls back to the defaults.");

  InstallLine (SETTINGS_ROW_KEYS, INSTALL_STYLE_KEY,
               "  [Up/Down/Tab] setting  [+/-] change  [0-9] type  [Enter]/[Esc] save and return");
  InstallLine (23, INSTALL_STYLE_DIM,
               "  A read-only medium keeps these values for this session; the screen says so.");
  InstallCentered (24, SSE42HV_COPYRIGHT_LINE, INSTALL_STYLE_DIM);

  LogInstallScreen ();
}

/**
  Apply the edited values: the timeout drives the menu countdown from the next
  paint, and the default entry is resolved against the current entry list.
**/
STATIC
VOID
SettingsApply (
  VOID
  )
{
  if (mConfigDefaultIndex == 0) {
    ConfigResolveDefault ();
  }

  if (mConfigDefaultIndex != 0) {
    mSelected = mConfigDefaultIndex - 1;
    if (mSelected >= mEntryCount) {
      mSelected = 0;
    }
  }
}

/**
  The settings screen.  C on the menu opens it; Enter or Esc saves and returns.
  Every key the menu already uses keeps working there: this screen only takes
  the ones the menu does not (digits, Tab, +/- and Left/Right while it is up).
**/
STATIC
VOID
ShowSettings (
  VOID
  )
{
  EFI_INPUT_KEY  Key;
  BOOLEAN        Got;
  BOOLEAN        Leave;
  BOOLEAN        Saved;
  EFI_STATUS     Status;
  UINTN          Digit;
  UINTN          Max;
  BOOLEAN        WasGraphical;
  CHAR8          Note[128];

  WasGraphical = Sse42HvBootGfxActive ();
  if (WasGraphical) {
    Sse42HvBootGfxEnd ();
    ClearScreenBoth ();
  }

  mSettingsSelected    = 0;
  mSettingsTyping      = FALSE;
  mSettingsStatus[0]   = '\0';
  mSettingsStatusStyle = INSTALL_STYLE_DIM;

  if (mConfigDefaultIndex == 0) {
    ConfigResolveDefault ();
  }

  if ((mEntryCount != 0) && (mConfigDefaultIndex > mEntryCount)) {
    mConfigDefaultIndex = 1;
    SettingsSyncDefaultText ();
  }

  LogLine (
    "SSE42HV-BOOTMENU: settings begin timeout=%d default=%s volume=%s",
    (UINT32)mConfigTimeout,
    mConfigDefaultText,
    mSelfVolumeLabel
    );
  SettingsBuildScreen ();
  InstallPaint ();

  Leave = FALSE;
  while (!Leave) {
    do {
      Got = WaitForKey (250, &Key);
    } while (!Got);

    if ((Key.ScanCode == SCAN_ESC) || (Key.UnicodeChar == CHAR_CARRIAGE_RETURN)) {
      Leave = TRUE;
      continue;
    }

    if ((Key.ScanCode == SCAN_UP) || (Key.ScanCode == SCAN_DOWN) ||
        (Key.ScanCode == SCAN_PAGE_UP) || (Key.ScanCode == SCAN_PAGE_DOWN) ||
        (Key.UnicodeChar == CHAR_TAB))
    {
      mSettingsSelected = (mSettingsSelected == 0) ? 1 : 0;
      mSettingsTyping   = FALSE;
      SettingsBuildScreen ();
      InstallPaint ();
      continue;
    }

    //
    // Digits: the first one after entering a field starts a fresh value, so
    // typing 4 on a field that showed 10 means 4, not 104.  A first digit on
    // the default entry starts from 0 and is clamped to the entry count.
    //
    if ((Key.UnicodeChar >= L'0') && (Key.UnicodeChar <= L'9')) {
      Digit = (UINTN)(Key.UnicodeChar - L'0');

      if (mSettingsSelected == 0) {
        if (!mSettingsTyping) {
          mConfigTimeout  = 0;
          mSettingsTyping = TRUE;
        }

        if (mConfigTimeout <= MENU_TIMEOUT_MAX / 10) {
          mConfigTimeout = mConfigTimeout * 10 + Digit;
          if (mConfigTimeout > MENU_TIMEOUT_MAX) {
            mConfigTimeout = MENU_TIMEOUT_MAX;
          }
        }

        LogLine ("SSE42HV-BOOTMENU: settings timeout=%d (not saved yet)", (UINT32)mConfigTimeout);
      } else {
        Max = (mEntryCount == 0) ? 1 : mEntryCount;
        if (!mSettingsTyping) {
          mConfigDefaultIndex = 0;
          mSettingsTyping     = TRUE;
        }

        if (mConfigDefaultIndex <= Max / 10) {
          mConfigDefaultIndex = mConfigDefaultIndex * 10 + Digit;
          if (mConfigDefaultIndex > Max) {
            mConfigDefaultIndex = Max;
          }

          if (mConfigDefaultIndex == 0) {
            mConfigDefaultIndex = 1;
          }

          SettingsSyncDefaultText ();
        }

        LogLine ("SSE42HV-BOOTMENU: settings default=%s (not saved yet)", mConfigDefaultText);
      }

      SettingsBuildScreen ();
      InstallPaint ();
      continue;
    }

    if ((Key.ScanCode == SCAN_DELETE) || (Key.UnicodeChar == 8)) {
      if (mSettingsTyping) {
        if (mSettingsSelected == 0) {
          mConfigTimeout /= 10;
        } else {
          mConfigDefaultIndex /= 10;
          if (mConfigDefaultIndex == 0) {
            mConfigDefaultIndex = 1;
          }

          SettingsSyncDefaultText ();
        }

        SettingsBuildScreen ();
        InstallPaint ();
      }

      continue;
    }

    if ((Key.UnicodeChar == L'+') || (Key.UnicodeChar == L'=') ||
        (Key.ScanCode == SCAN_RIGHT))
    {
      if (mSettingsSelected == 0) {
        if (mConfigTimeout < MENU_TIMEOUT_MAX) {
          mConfigTimeout++;
        }
      } else {
        if (mConfigDefaultIndex < ((mEntryCount == 0) ? 1 : mEntryCount)) {
          mConfigDefaultIndex++;
        } else if (mConfigDefaultIndex == 0) {
          mConfigDefaultIndex = 1;
        }

        SettingsSyncDefaultText ();
      }

      mSettingsTyping = FALSE;
      SettingsBuildScreen ();
      InstallPaint ();
      continue;
    }

    if ((Key.UnicodeChar == L'-') || (Key.ScanCode == SCAN_LEFT)) {
      if (mSettingsSelected == 0) {
        mConfigTimeout = (mConfigTimeout > 0) ? (mConfigTimeout - 1) : 0;
      } else {
        if (mConfigDefaultIndex > 1) {
          mConfigDefaultIndex--;
        }

        SettingsSyncDefaultText ();
      }

      mSettingsTyping = FALSE;
      SettingsBuildScreen ();
      InstallPaint ();
      continue;
    }

    //
    // Any other key is ignored: the screen never traps the operator, and the
    // keys the menu itself uses are not stolen while this page is up.
    //
  }

  SettingsApply ();

  Saved = ConfigSave (&Status);
  if (Saved) {
    AsciiSPrint (Note, sizeof (Note), "SAVED to %a - it survives a reboot", "\\SSE42HV\\BOOTMENU.CFG");
    mSettingsStatusStyle = INSTALL_STYLE_KEY;
  } else {
    AsciiSPrint (
      Note,
      sizeof (Note),
      "COULD NOT SAVE (%r) - read-only medium? These values apply to this session only",
      Status
      );
    mSettingsStatusStyle = INSTALL_STYLE_ALERT;
  }

  AsciiSPrint (mSettingsStatus, sizeof (mSettingsStatus), "%a", Note);
  SettingsBuildScreen ();
  InstallPaint ();
  LogLine ("SSE42HV-BOOTMENU: settings %a", Note);
  gBS->Stall (1800 * 1000);

  if (WasGraphical) {
    if (!Sse42HvBootGfxBegin ()) {
      ClearScreenBoth ();
    }
  }
}

//
// ---------------------------------------------------------------------------
// Diagnostics screen (D on the menu).  Read-only, and the only place where the
// whole story is in one view:
//
//   page 1 - why the hypervisor is (or is not) active: CPUID, the brand
//            string, IA32_FEATURE_CONTROL and the driver's own status;
//   page 2 - what media enumeration produced: EFI_BLOCK_IO versus
//            SimpleFileSystem, and the block-device fallback's FAT32 scan.
//
// It reuses the installer's row model and painters, like the settings screen,
// so the 80x25 console and a GOP/VBE mode show the same words.
//
// ---------------------------------------------------------------------------
//

STATIC
VOID
DiagAddLine (
  IN UINT8        Style,
  IN CONST CHAR8  *Format,
  ...
  )
{
  VA_LIST  Marker;
  CHAR8    Full[160];
  UINTN    Length;

  if (mDiagLineCount >= MENU_DIAG_LINE_MAX) {
    return;
  }

  VA_START (Marker, Format);
  AsciiVSPrint (Full, sizeof (Full), Format, Marker);
  VA_END (Marker);

  //
  // The row model is 79 columns and InstallLine() would truncate silently.
  // A line that does not fit is a defect in this file, not a user-facing fact,
  // so it is named in the marker stream where a headless run can see it.
  //
  Length = AsciiStrLen (Full);
  if (Length > MENU_COLS) {
    LogLine (
      "SSE42HV-BOOTMENU: diag line too long (%d > %d): %a",
      (UINT32)Length, (UINT32)MENU_COLS, Full
      );
  }

  AsciiSPrint (mDiagLines[mDiagLineCount], MENU_COLS + 1, "%a", Full);
  mDiagLineStyle[mDiagLineCount] = Style;
  mDiagLineCount++;
}

/**
  The "what does the fallback say" sentence: the four states the block scan can
  distinguish, kept apart because they lead to different next steps.
**/
STATIC
CONST CHAR8 *
DiagFallbackVerdict (
  VOID
  )
{
  if ((mDiagMedia.SfsHandles == 0) && (mDiagMedia.BlockHandles == 0)) {
    return "no block device and no file system: the firmware withheld its storage";
  }

  if (mDiagMedia.UnboundLoaders != 0) {
    return "the loader is on a FAT32 volume, but no SimpleFileSystem is bound";
  }

  if (mDiagMedia.LoaderVolumes != 0) {
    if (mDiagMedia.Entries == 0) {
      return "the only \\EFI\\BOOT\\BOOTX64.EFI found is this menu's own file";
    }

    return "a FAT32 volume carries \\EFI\\BOOT\\BOOTX64.EFI";
  }

  if ((mDiagMedia.SfsHandles != 0) || (mDiagMedia.Fat32 != 0)) {
    return "volumes exist, none carries \\EFI\\BOOT\\BOOTX64.EFI";
  }

  return "no FAT32 volume was found on any block device";
}

/**
  Page 4 of [D]: the USB host controllers and their legacy-ownership state.

  Read-only.  Reading USBLEGSUP (EHCI config space, offset from HCCPARAMS.EECP)
  and USB_LEGKEY (UHCI config 0xC0) does not take ownership, so this page can
  answer "is the BIOS's SMM currently driving these controllers?" without
  touching the INT 13h path the menu booted through.  It is the pre-flight the
  [U] screen is based on.
**/
STATIC
VOID
DiagAddUsbProbe (
  VOID
  )
{
  SSE42HV_USB_CONTROLLER  List[SSE42HV_USB_MAX_CONTROLLERS];
  UINTN                   Count;
  UINTN                   Index;
  CONST CHAR8             *Kind;

  Count = Sse42HvUsbProbeCollect (List, SSE42HV_USB_MAX_CONTROLLERS);

  DiagAddLine (INSTALL_STYLE_HEADER, "USB CONTROLLERS - PCI config reads only, nothing bound");
  if (Count == 0) {
    DiagAddLine (INSTALL_STYLE_WARN, "  no USB host controller (class 0C03xx) found on PCI");
    return;
  }

  for (Index = 0; Index < Count; Index++) {
    switch (List[Index].ProgInterface) {
      case 0x00: Kind = "UHCI"; break;
      case 0x10: Kind = "OHCI"; break;
      case 0x20: Kind = "EHCI"; break;
      case 0x30: Kind = "XHCI"; break;
      default:   Kind = "USB "; break;
    }

    DiagAddLine (
      INSTALL_STYLE_NORMAL,
      "  %d %04x:%04x %a %02x:%02x.%x bar=0x%08x",
      (UINT32)Index,
      (UINT32)List[Index].VendorId,
      (UINT32)List[Index].DeviceId,
      Kind,
      (UINT32)List[Index].Bus,
      (UINT32)List[Index].Device,
      (UINT32)List[Index].Function,
      (UINT32)List[Index].Bar
      );

    if ((List[Index].ProgInterface == 0x20) && List[Index].HasEhciLegSup) {
      DiagAddLine (
        INSTALL_STYLE_NORMAL,
        "      USBLEGSUP@%02x=0x%08x BIOS-owned=%d OS-owned=%d",
        (UINT32)List[Index].EhciLegSupOffset,
        (UINT32)List[Index].EhciLegSup,
        (UINT32)((List[Index].EhciLegSup >> 16) & 1),
        (UINT32)((List[Index].EhciLegSup >> 24) & 1)
        );
      DiagAddLine (
        INSTALL_STYLE_DIM,
        "      USBLEGCTLSTS=0x%08x SMI-enables=0x%04x",
        (UINT32)List[Index].EhciLegCtl,
        (UINT32)(List[Index].EhciLegCtl & 0xFFFF)
        );
    }

    if ((List[Index].ProgInterface == 0x00) && List[Index].HasUhciLegKey) {
      DiagAddLine (
        INSTALL_STYLE_NORMAL,
        "      USBLEGKEY@0xC0=0x%04x legacy-support=%d",
        (UINT32)List[Index].UhciLegKey,
        (UINT32)((List[Index].UhciLegKey >> 15) & 1)
        );
    }
  }

  DiagAddLine (
    INSTALL_STYLE_DIM,
    "  [U] claims these for the native stack; that stops INT13 USB until reboot"
    );
}

/**
  Add Text as up to four wrapped lines, each prefixed with Indent.  Used for
  the driver's verbatim refusal sentence, which is longer than one row and too
  important to truncate (the [D] screen is the only channel on this board).
**/
STATIC
VOID
DiagAddWrapped (
  IN UINT8        Style,
  IN CONST CHAR8  *Indent,
  IN CONST CHAR8  *Text
  )
{
  CHAR8  Line[MENU_COLS + 1];
  CHAR8  Chunk[MENU_COLS + 1];
  UINTN  IndentLength;
  UINTN  Room;
  UINTN  Used;
  UINTN  Length;
  UINTN  Take;
  UINTN  BreakAt;

  IndentLength = AsciiStrLen (Indent);
  if (IndentLength >= MENU_COLS) {
    return;
  }

  Room = MENU_COLS - IndentLength;
  Used = 0;

  while ((*Text != '\0') && (Used < 4)) {
    Length = AsciiStrLen (Text);
    if (Length <= Room) {
      Take = Length;
    } else {
      BreakAt = Room;
      while ((BreakAt > 0) && (Text[BreakAt] != ' ')) {
        BreakAt--;
      }

      Take = (BreakAt != 0) ? BreakAt : Room;
    }

    CopyMem (Chunk, Text, Take);
    Chunk[Take] = '\0';

    AsciiSPrint (Line, sizeof (Line), "%a%a", Indent, Chunk);
    DiagAddLine (Style, "%a", Line);

    Text += Take;
    while (*Text == ' ') {
      Text++;
    }

    Used++;
  }

  if (*Text != '\0') {
    DiagAddLine (Style, "%a...", Indent);
  }
}

/**
  Append the live BIOS INT 13h probe: one row per drive number a PC BIOS may
  use.  This page is the board-side answer "is the medium reachable through
  INT13 at all, and with which drive number / EDD support?", independent of
  whether Int13BlockIoDxe was dispatched.

  Nothing here writes: the probe's own below-1MB buffer, the BIOS's stack and
  INT 13h reads of LBA 0 only.
**/
STATIC
VOID
DiagAddInt13Probe (
  VOID
  )
{
  CONST INT13_PROBE_DRIVE  *Drive;
  CHAR8                    Edd[16];
  CHAR8                    Geom[24];
  CHAR8                    Read[24];
  CHAR8                    Before[64];
  CHAR8                    After[64];
  CHAR8                    Line[MENU_COLS + 1];
  UINTN                    Index;

  DiagAddLine (
    INSTALL_STYLE_HEADER,
    "BIOS INT13 - live per-drive probe (read-only: LBA 0 reads, no writes)"
    );

  if (!Int13ProbeDone () || (Int13ProbeCount () == 0)) {
    DiagAddLine (INSTALL_STYLE_WARN, "  probe did not run: %a", Int13ProbeStatus ());
    return;
  }

  Int13ProbeReadableText (FALSE, Before, sizeof (Before));
  Int13ProbeReadableText (TRUE, After, sizeof (After));

  for (Index = 0; Index < Int13ProbeCount (); Index++) {
    Drive = Int13ProbeAt (Index);
    if (Drive == NULL) {
      break;
    }

    if (Drive->EddSignature) {
      AsciiSPrint (
        Edd,
        sizeof (Edd),
        "e%x.%x%a",
        (UINT32) (Drive->EddVersion >> 4),
        (UINT32) (Drive->EddVersion & 0xF),
        Drive->Extended ? "x" : "-"
        );
    } else {
      AsciiSPrint (Edd, sizeof (Edd), "%a", Drive->EddAnswered ? "e?bx" : "e--");
    }

    if (Drive->GeomOk) {
      AsciiSPrint (
        Geom,
        sizeof (Geom),
        "g%u/%u/%u",
        (UINT32) Drive->Cylinders,
        (UINT32) Drive->Heads,
        (UINT32) Drive->Sectors
        );
    } else {
      AsciiSPrint (Geom, sizeof (Geom), "g---");
    }

    //
    // "r=<first pass>/<after reset>": 42 EDD read, 02 CHS read, -- none.
    // A non-zero INT 13h AH is shown when both passes failed with a status.
    //
    if ((Drive->ReadKind == 0) && (Drive->AfterKind == 0) &&
        ((Drive->ReadStatus != 0) || (Drive->AfterStatus != 0)))
    {
      AsciiSPrint (
        Read,
        sizeof (Read),
        "r=%02x/%02x",
        (UINT32) Drive->ReadStatus,
        (UINT32) Drive->AfterStatus
        );
    } else {
      AsciiSPrint (
        Read,
        sizeof (Read),
        "r=%a/%a",
        (Drive->ReadKind == 0) ? "--" : ((Drive->ReadKind == 0x42) ? "42" : "02"),
        (Drive->AfterKind == 0) ? "--" : ((Drive->AfterKind == 0x42) ? "42" : "02")
        );
    }

    if (Drive->ParamsOk) {
      AsciiSPrint (
        Line,
        sizeof (Line),
        "  d%02x t%02x %a n=%lu b=%u %a %a %02x%02x%02x%02x",
        (UINT32) Drive->Drive,
        (UINT32) Drive->Type,
        Edd,
        Drive->SectorCount,
        (UINT32) Drive->SectorSize,
        Geom,
        Read,
        (UINT32) Drive->FirstBytes[0],
        (UINT32) Drive->FirstBytes[1],
        (UINT32) Drive->FirstBytes[2],
        (UINT32) Drive->FirstBytes[3]
        );
    } else {
      AsciiSPrint (
        Line,
        sizeof (Line),
        "  d%02x t%02x %a n=- b=- %a %a %02x%02x%02x%02x",
        (UINT32) Drive->Drive,
        (UINT32) Drive->Type,
        Edd,
        Geom,
        Read,
        (UINT32) Drive->FirstBytes[0],
        (UINT32) Drive->FirstBytes[1],
        (UINT32) Drive->FirstBytes[2],
        (UINT32) Drive->FirstBytes[3]
        );
    }

    DiagAddLine (INSTALL_STYLE_NORMAL, "%a", Line);
    LogLine ("SSE42HV-BOOTMENU: int13 %a", Line);

    //
    // The medium identity the boot list deduplicates on.  Two drive numbers
    // that alias one stick answer the SAME EDD 3.0 device path, so they carry
    // the same value here; two different sticks do not.  A zero means this
    // BIOS did not answer a usable path and the menu cannot collapse aliases
    // for this drive.
    //
    if (Drive->MediaHash != 0) {
      DiagAddLine (
        INSTALL_STYLE_DIM,
        "    d%02x medium edd=0x%lx path_len=%d (equal values = one medium)",
        (UINT32) Drive->Drive,
        Drive->MediaHash,
        (UINT32) Drive->MediaPathLength
        );
      LogLine (
        "SSE42HV-BOOTMENU: int13 medium d%02x edd=0x%lx path_len=%d",
        (UINT32) Drive->Drive,
        Drive->MediaHash,
        (UINT32) Drive->MediaPathLength
        );
    }
  }

  //
  // The re-enumeration answer, as two drive-number sets.  Only drives that
  // were NOT readable were reset/recalibrated, so if the BIOS re-scans on a
  // reset the after set gains a number; if it does not (the normal legacy-USB
  // behaviour) the sets are identical and a newly plugged medium can only be
  // found by a reboot.
  //
  DiagAddLine (INSTALL_STYLE_NORMAL, "  readable before reset: %a", Before);
  DiagAddLine (
    INSTALL_STYLE_NORMAL,
    "  readable after reset:  %a (%a)",
    After,
    Int13ProbeResetChanged () ? "RE-ENUMERATED" : "unchanged"
    );
  LogLine ("SSE42HV-BOOTMENU: int13 readable before=%a after=%a changed=%d",
           Before, After, Int13ProbeResetChanged () ? 1 : 0);
}

/**
  The sector-0 verdict of one block, as the four states the scan can prove:

    55AA    the read succeeded and the MBR signature is there
    none    the read succeeded and there is no 0x55AA (a superfloppy or a VBR)
    RDFAIL  media present and the right block size, but the read failed
    NOMED   MediaPresent is FALSE, so no read was attempted
    BADSZ   the block size is outside 512..4096, so no read was attempted
**/
STATIC
CONST CHAR8 *
DiagBlockMbrText (
  IN CONST MENU_DIAG_BLOCK  *Block
  )
{
  if (!Block->Present) {
    return "NOMED";
  }

  if ((Block->BlockSize < 512) || (Block->BlockSize > sizeof (mDiagSector))) {
    return "BADSZ";
  }

  if (!Block->ReadOk) {
    return "RDFAIL";
  }

  return Block->MbrSignature ? "55AA" : "none";
}

/**
  The decision rule's "same", computed instead of left to the eye: the index of
  the block from the OTHER producer side (Int13 vs native) that agrees on
  BlockSize, LastBlock and sector 0.  A partition view is compared only with
  another partition view, because a partition's LBA 0 is its VBR, not the
  disk's MBR.  MENU_DIAG_BLOCK_MAX means no match and prints `same=none`, which
  is the "native view wrong or unreadable" branch of the rule.
**/
STATIC
UINTN
DiagBlockPair (
  IN UINTN  Index
  )
{
  MENU_DIAG_BLOCK  *A;
  MENU_DIAG_BLOCK  *B;
  UINTN            Other;

  A = &mDiagMedia.Block[Index];
  for (Other = 0; Other < mDiagMedia.Blocks; Other++) {
    if (Other == Index) {
      continue;
    }

    B = &mDiagMedia.Block[Other];
    if (A->IsInt13 == B->IsInt13) {
      continue;
    }

    if (A->LogicalPartition != B->LogicalPartition) {
      continue;
    }

    if (!A->Present || !B->Present) {
      continue;
    }

    if (!A->ReadOk || !B->ReadOk) {
      continue;
    }

    if (A->BlockSize != B->BlockSize) {
      continue;
    }

    if (A->LastBlock != B->LastBlock) {
      continue;
    }

    if (A->MbrSignature != B->MbrSignature) {
      continue;
    }

    if (CompareMem (A->First4, B->First4, sizeof (A->First4)) != 0) {
      continue;
    }

    return Other;
  }

  return MENU_DIAG_BLOCK_MAX;
}

/**
  Build the diagnostic text: one line per fact, in reading order.  The pager
  below shows 21 of these per page, so nothing is truncated away unread.
**/
STATIC
VOID
DiagBuildLines (
  VOID
  )
{
  CHAR8            EcxBits[64];
  CHAR8            GuestBits[64];
  CHAR8            EdxBits[32];
  CHAR8            StatusName[24];
  CHAR8            Same[16];
  CHAR8            BlockLine[MENU_DIAG_LINE_MAX];
  UINTN            Index;
  UINTN            Match;
  MENU_DIAG_BLOCK  *Block;
  MENU_DIAG_VOL    *Vol;

  mDiagLineCount = 0;

  AsciiSPrint (StatusName, sizeof (StatusName), "%r", mDiagDriver.Status);
  DiagFormatBits (mDiagCpu.Ecx, mDiagEcxKeyBits, ARRAY_SIZE (mDiagEcxKeyBits),
                  EcxBits, sizeof (EcxBits));
  //
  // The guest word is decoded with the same table as the host word, so a
  // reader can compare like with like - but it is only produced when the
  // driver published one; an unpublished guest word must never be rendered
  // from the host's bits.
  //
  if (mDiagCpu.GuestValid) {
    DiagFormatBits (mDiagCpu.GuestEcx, mDiagEcxKeyBits, ARRAY_SIZE (mDiagEcxKeyBits),
                    GuestBits, sizeof (GuestBits));
  } else {
    GuestBits[0] = '\0';
  }
  DiagFormatBits (mDiagCpu.Edx, mDiagEdxKeyBits, ARRAY_SIZE (mDiagEdxKeyBits),
                  EdxBits, sizeof (EdxBits));

  //
  // Page 1: the hypervisor.  The driver's own refusal comes FIRST (v60): on a
  // board with no serial port this page is the only place its sentence and its
  // raw values are visible, and the rest of the page is the context that makes
  // them actionable.
  //
  if (HypervisorActive ()) {
    DiagAddLine (INSTALL_STYLE_NORMAL, "VERDICT: hypervisor ACTIVE - the driver's protocol is installed");
  } else {
    if (mDiagRefusalSeen) {
      DiagAddLine (INSTALL_STYLE_WARN, "REFUSED by the driver: %a", mDiagRefusal->StageName);
      DiagAddWrapped (INSTALL_STYLE_NORMAL, "  ", mDiagRefusal->Detail);

      if ((mDiagRefusal->Step != 0) || (mDiagRefusal->StepCount != 0) ||
          (mDiagRefusal->Failed != 0))
      {
        DiagAddLine (
          INSTALL_STYLE_NORMAL,
          "  check %d of %d, %d failed",
          (UINT32)mDiagRefusal->Step,
          (UINT32)mDiagRefusal->StepCount,
          (UINT32)mDiagRefusal->Failed
          );
      }

      if ((mDiagRefusal->Value0 | mDiagRefusal->Value1 |
           mDiagRefusal->Value2 | mDiagRefusal->Value3) != 0)
      {
        DiagAddLine (INSTALL_STYLE_NORMAL, "  v0=0x%016lx  v1=0x%016lx",
                     mDiagRefusal->Value0, mDiagRefusal->Value1);
        DiagAddLine (INSTALL_STYLE_NORMAL, "  v2=0x%016lx  v3=0x%016lx",
                     mDiagRefusal->Value2, mDiagRefusal->Value3);
      }
    }

    DiagAddLine (INSTALL_STYLE_WARN, "VERDICT: hypervisor NOT ACTIVE (driver %a, 0x%lx)",
                 StatusName, (UINT64)mDiagDriver.Status);
    DiagAddLine (INSTALL_STYLE_NORMAL, "  cause: %a", DiagRefusalText ());
    DiagAddLine (INSTALL_STYLE_KEY, "  ACTION: %a", mDiagAction1);
    DiagAddLine (INSTALL_STYLE_KEY, "          %a", mDiagAction2);
    if (CompareMem (mDiagCause, "msr-locked", 11) == 0) {
      //
      // The board-specific names: the expected finding on this AMI board is
      // FEATURE_CONTROL=0x1, and the setup item/CMOS bit are the two ways an
      // operator can turn VT-x back on.  Named, never guessed: if the MSR does
      // not read 0x1 this branch does not print.
      //
      DiagAddLine (INSTALL_STYLE_DIM, "  AMI ROM setup item 0x1557 is \"Intel(R) Virtualization Tech\"");
      DiagAddLine (INSTALL_STYLE_DIM, "  CMOS toggle: bit 7 of 0xAA (the same setting, no setup screen)");
    }
  }

  DiagAddLine (INSTALL_STYLE_NORMAL, "  CPU: family %d model 0x%x stepping 0x%x",
               mDiagCpu.Family, mDiagCpu.Model, mDiagCpu.Stepping);
  DiagAddLine (INSTALL_STYLE_NORMAL, "  brand: %a", mDiagCpu.Brand);

  if (mDiagCpu.Cpuid1) {
    //
    // THREE different things used to be two lines here, and a reader could not
    // tell them apart:
    //
    //   1. the HOST word.  The menu reads CPUID.1 itself, before any guest
    //      exists; this is that answer, and it is labelled "host";
    //   2. the GUEST word.  Only the driver can produce it (CpuidGuestEcx), so
    //      it is shown from the record the driver publishes - or the page says
    //      it is not published yet, and never substitutes the host word;
    //   3. the POLICY.  Named names with target values, not a decode of either
    //      word: VMX/PDCM/PCID/TSC_DEADLINE are hidden because this virtual CPU
    //      cannot honour them, the emulated set is advertised, OSXSAVE follows
    //      the guest's CR4 and x2APIC follows the platform profile.
    //
    // The previous page printed the host hex, then that word's decoded bits,
    // then the sentence "guest CPUID: VMX hidden; SSE4.1/4.2/POPCNT/XSAVE
    // advertised".  Decoding the hex with the page's own table gives only
    // VMX SSE4.1 XSAVE, but the adjacent names read like a decode of it, and
    // the resulting "x2APIC is advertised" reading was investigated as a hang
    // cause.  It was the host word and the policy vocabulary, not the guest.
    //
    DiagAddLine (
      INSTALL_STYLE_NORMAL,
      "  host CPUID.1:ECX=0x%08x  (this menu, before any guest)",
      mDiagCpu.Ecx
      );
    DiagAddLine (INSTALL_STYLE_DIM, "    host bits: %a", EcxBits);
    DiagAddLine (INSTALL_STYLE_NORMAL, "  host CPUID.1:EDX=0x%08x  %a",
                 mDiagCpu.Edx, EdxBits);
    if (mDiagCpu.GuestValid) {
      DiagAddLine (
        INSTALL_STYLE_KEY,
        "  guest CPUID.1:ECX=0x%08x  (published by the driver)",
        mDiagCpu.GuestEcx
        );
      DiagAddLine (INSTALL_STYLE_DIM, "    guest bits: %a", GuestBits);
    } else {
      DiagAddLine (INSTALL_STYLE_WARN,
                   "  guest CPUID.1:ECX - not published yet");
      DiagAddLine (INSTALL_STYLE_DIM,
                   "    the driver publishes it when it fixes the platform;");
      DiagAddLine (INSTALL_STYLE_DIM,
                   "    the word above is the HOST's, not the guest's");
    }
    DiagAddLine (INSTALL_STYLE_NORMAL, "  guest policy (target, not a decode):");
    DiagAddLine (INSTALL_STYLE_NORMAL,
                 "    VMX=hidden PDCM=hidden PCID=hidden TSC_DEADLINE=hidden");
    DiagAddLine (
      INSTALL_STYLE_NORMAL,
      "    SSE4.1=1 SSE4.2=1 POPCNT=1 XSAVE=1 OSXSAVE=CR4 x2APIC=%a HYPERVISOR=1",
      mDiagCpu.GuestValid
        ? ((mDiagCpu.GuestEcx & BIT21) ? "1" : "0")
        : "profile"
      );
  } else {
    DiagAddLine (INSTALL_STYLE_WARN, "  CPUID.1:ECX - not available (max basic leaf %d)",
                 mDiagCpu.MaxLeaf);
  }

  if (mDiagCpu.FeatureControlRead) {
    DiagAddLine (
      INSTALL_STYLE_NORMAL,
      "  MSR 3Ah=0x%016lx LOCK=%d SMX-in=%d SMX-out=%d",
      mDiagCpu.FeatureControl,
      (UINT32)(mDiagCpu.FeatureControl & BIT0),
      (UINT32)((mDiagCpu.FeatureControl & BIT1) >> 1),
      (UINT32)((mDiagCpu.FeatureControl & BIT2) >> 2)
      );
    if (mDiagMsrText[0] != '\0') {
      DiagAddLine (INSTALL_STYLE_NORMAL, "  -> %a", mDiagMsrText);
    }
  } else {
    DiagAddLine (INSTALL_STYLE_NORMAL,
                 "  MSR 3Ah - not read: CPUID.1:ECX[5]=0, so the MSR does not exist");
  }

  //
  // The virtualization NVRAM flow: the decision is a distinct outcome, so a
  // user reading [D] can tell "no BIOS change needed" from "locked, offer
  // available" from "locked and refused".
  //
  VtxPrepare ();
  DiagAddLine (INSTALL_STYLE_HEADER, "VIRTUALIZATION NVRAM (the [V] flow)");
  DiagAddLine (
    INSTALL_STYLE_NORMAL,
    "  decision: %a (%a)",
    VtxEnableDecisionName (mVtxResult.Decision),
    mVtxResult.ReasonCode
    );
  if (mVtxResult.HasTarget) {
    DiagAddLine (
      INSTALL_STYLE_NORMAL,
      "  derived: CMOS 0x%02x bit %u mask 0x%02x  sum=0x%04x verified=%d covered=%d",
      (UINT32)mVtxResult.CmosLogical, (UINT32)mVtxResult.CmosBit,
      (UINT32)mVtxResult.CmosMask,
      (UINT32)((mVtxResult.ChecksumCount != 0) ? mVtxResult.Computed[0] : 0),
      mVtxResult.ChecksumVerified ? 1 : 0,
      mVtxResult.CoversTarget ? 1 : 0
      );
  }
  DiagAddWrapped (INSTALL_STYLE_NORMAL, "  ", mVtxHeadline);
  if (mVtxReport[0] != 0) {
    DiagAddLine (INSTALL_STYLE_WARN, "  %a", mVtxReport);
  }

  DiagAddLine (INSTALL_STYLE_NORMAL, "  driver: %a 0x%lx stage=%a",
               StatusName, (UINT64)mDiagDriver.Status, mDiagDriver.Stage);
  DiagAddLine (INSTALL_STYLE_NORMAL, "  %a", mDiagDriver.Reason);
  if (!HypervisorActive () && !mDiagRefusalSeen) {
    DiagAddLine (INSTALL_STYLE_DIM,
                 "  no refusal record: the driver's named refusal is only on its serial log");
  }

  DiagAddLine (INSTALL_STYLE_DIM, "");
  DiagAddLine (INSTALL_STYLE_NORMAL,
               "  media: EFI_BLOCK_IO=%d SimpleFileSystem=%d opened=%d entries=%d",
               (UINT32)mDiagMedia.BlockHandles,
               (UINT32)mDiagMedia.SfsHandles,
               (UINT32)mDiagMedia.OpenedCount,
               (UINT32)mDiagMedia.Entries);
  DiagAddLine (INSTALL_STYLE_NORMAL, "  fallback: %a", DiagFallbackVerdict ());

  //
  // Page 2: the media enumeration, one line per device and per volume.
  //
  DiagAddLine (INSTALL_STYLE_HEADER, "MEDIA - EFI_BLOCK_IO versus SimpleFileSystem");
  //
  // The rule the block rows below exist to apply.  It is the first thing on
  // the media page so a photograph of that page explains itself: the two views
  // are the BIOS's Int13(...) and the native PciRoot/.../USB(...) block device
  // for the same stick.
  //
  DiagAddLine (
    INSTALL_STYLE_KEY,
    "DECISION: same geometry AND same sector 0 on both views => Partition/Fat"
    );
  DiagAddLine (
    INSTALL_STYLE_KEY,
    "          native geometry wrong or s0 unreadable => ScsiDisk/UsbMassStorage"
    );
  DiagAddLine (INSTALL_STYLE_NORMAL, "  EFI_BLOCK_IO handles=%d  SimpleFileSystem handles=%d",
               (UINT32)mDiagMedia.BlockHandles, (UINT32)mDiagMedia.SfsHandles);
  DiagAddLine (INSTALL_STYLE_NORMAL, "  volumes opened=%d  menu entries=%d  FAT32=%d FAT16=%d",
               (UINT32)mDiagMedia.OpenedCount, (UINT32)mDiagMedia.Entries,
               (UINT32)mDiagMedia.Fat32, (UINT32)mDiagMedia.Fat16);
  DiagAddLine (
    INSTALL_STYLE_NORMAL,
    "  VOLDIAG: BlockIo=%d DiskIo=%d SimpleFs=%d Partition=%d opened=%d rejected=%d",
    (UINT32) mDiagMedia.BlockHandles,
    (UINT32) mDiagMedia.DiskHandles,
    (UINT32) mDiagMedia.SfsHandles,
    (UINT32) mDiagMedia.PartitionHandles,
    (UINT32) mDiagMedia.OpenedCount,
    (UINT32) mDiagMedia.SfsRejected
    );
  //
  // The two lines that separate `blk=11` into "which producer" and answer the
  // PCI question without the standalone diagnostic image: does ANY PciIo handle
  // exist, and does the root bridge's own config cycle see 00:1d.0-7?
  //
  DiagAddLine (
    INSTALL_STYLE_NORMAL,
    "  VOLDIAG: blockio int13=%d usb=%d ata=%d other=%d  PciIo=%d",
    (UINT32) mDiagMedia.BlockInt13,
    (UINT32) mDiagMedia.BlockUsb,
    (UINT32) mDiagMedia.BlockAta,
    (UINT32) mDiagMedia.BlockOther,
    (UINT32) mDiagMedia.PciIoHandles
    );
  {
    CHAR8  MaskText[9];

    DiagAddLine (
      INSTALL_STYLE_NORMAL,
      "  VOLDIAG: 1d fn0-7=%a  (raw bus 0 dev 1d; P=present)",
      DiagMaskText (mDiagMedia.Mask1d, mDiagMedia.Mask1dValid, MaskText)
      );
  }
  //
  // When no root bridge answered, say so on the page rather than printing an
  // all-question-mark mask that looks like a failed read only by accident.
  //
  if (!mDiagMedia.Mask1dValid) {
    DiagAddLine (INSTALL_STYLE_WARN,
                 "  PCI: no root bridge answered the 00:1d config read");
  }
  for (Index = 0; Index < MENU_DIAG_SFS_MAX; Index++) {
    CHAR8  PathLine[128];

    if (!mDiagMedia.Sfs[Index].Present) {
      continue;
    }

    DiagAddLine (
      INSTALL_STYLE_NORMAL,
      "  sfs%d opened=%d OpenVolume=%r",
      (UINT32) Index,
      mDiagMedia.Sfs[Index].Opened ? 1 : 0,
      mDiagMedia.Sfs[Index].OpenStatus
      );
    //
    // A device path can exceed the 79-column page on any real firmware; wrap
    // it instead of feeding DiagAddLine a line it must report as too long.
    //
    AsciiSPrint (PathLine, sizeof (PathLine), "path: %a", mDiagMedia.Sfs[Index].Path);
    DiagAddWrapped (INSTALL_STYLE_DIM, "    ", PathLine);
  }
  DiagAddLine (INSTALL_STYLE_DIM, "");

  //
  // Every EFI_BLOCK_IO handle, not the first eight.  The pager is the only
  // height limit: a row that does not fit continues on the next page, and the
  // BLOCKS line below plus the n/N in every row make that explicit.  Nothing
  // here is dropped without a line that says so.
  //
  DiagAddLine (
    INSTALL_STYLE_HEADER,
    "BLOCKS %d live of %d EFI_BLOCK_IO handles - fresh walk #%d, row n/N",
    (UINT32)mDiagMedia.LiveRows,
    (UINT32)mDiagMedia.BlockHandles,
    (UINT32)mDiagMedia.Gather
    );
  if (mDiagMedia.CachedRows != 0) {
    //
    // Rows below the live ones, not instead of them: the pre-claim Int13 record
    // is shown because its handle is no longer in the database, and the live
    // total above deliberately does not count it.
    //
    DiagAddLine (
      INSTALL_STYLE_WARN,
      "  + %d pre-[U] Int13 row(s) kept: handle no longer published",
      (UINT32)mDiagMedia.CachedRows
      );
  }
  if (mDiagMedia.BlockOther != 0) {
    DiagAddLine (
      INSTALL_STYLE_WARN,
      "  %d handle(s) classified other: no Int13/USB/ATA producer path",
      (UINT32)mDiagMedia.BlockOther
      );
  }
  if (mDiagMedia.BlockSkipped != 0) {
    DiagAddLine (
      INSTALL_STYLE_WARN,
      "  %d handle(s) had no readable BlockIo and are NOT listed",
      (UINT32)mDiagMedia.BlockSkipped
      );
  }
  if ((mDiagMedia.BlockHandles > mDiagMedia.BlockSkipped) &&
      ((mDiagMedia.BlockHandles - mDiagMedia.BlockSkipped) > MENU_DIAG_BLOCK_MAX))
  {
    DiagAddLine (
      INSTALL_STYLE_WARN,
      "  capped at MENU_DIAG_BLOCK_MAX=%d: %d handle(s) NOT listed - raise it",
      (UINT32)MENU_DIAG_BLOCK_MAX,
      (UINT32)(mDiagMedia.BlockHandles - mDiagMedia.BlockSkipped - MENU_DIAG_BLOCK_MAX)
      );
  }
  if (mDiagMedia.LiveRows == 0) {
    DiagAddLine (INSTALL_STYLE_WARN, "  no EFI_BLOCK_IO handle to read: nothing to scan");
  }
  DiagAddLine (
    INSTALL_STYLE_NORMAL,
    "  sz=BlockSize last=LastBlock id=MediaId pt=partition entries found"
    );
  DiagAddLine (
    INSTALL_STYLE_NORMAL,
    "  mbr=55AA|none|RDFAIL|NOMED|BADSZ  s0=sector 0 bytes 0-3"
    );
  DiagAddLine (
    INSTALL_STYLE_NORMAL,
    "  ro=ReadOnly rm=Removable mp=MediaPresent sfs=SimpleFs"
    );
  DiagAddLine (
    INSTALL_STYLE_NORMAL,
    "  lp=LogicalPartition dio=DiskIo on the handle (Partition/Fat need both)"
    );
  DiagAddLine (
    INSTALL_STYLE_NORMAL,
    "  same=blkN: the other view (Int13 vs native) agrees on sz+last+s0"
    );
  DiagAddLine (
    INSTALL_STYLE_NORMAL,
    "  note \"cached before [U]\": BIOS sector 0 from the pre-claim snapshot"
    );
  DiagAddLine (
    INSTALL_STYLE_NORMAL,
    "  note \"handle gone\": row kept after its handle left the handle list"
    );

  for (Index = 0; Index < mDiagMedia.Blocks; Index++) {
    Block = &mDiagMedia.Block[Index];
    Match = DiagBlockPair (Index);
    if (Match < MENU_DIAG_BLOCK_MAX) {
      AsciiSPrint (Same, sizeof (Same), "same=blk%02d", (UINT32)(Match + 1));
    } else {
      AsciiSPrint (Same, sizeof (Same), "same=none");
    }

    //
    // Row 1: the geometry and the table facts.  Row 2: the media flags,
    // sector 0 and the producer path.  Two lines per block is what keeps every
    // required field on one screen-width page instead of truncating the path.
    //
    AsciiSPrint (
      BlockLine,
      sizeof (BlockLine),
      "blk%02d/%02d %uB last=%lu id=%u mbr=%a pt=%u %a",
      (UINT32)(Index + 1),
      (UINT32)mDiagMedia.Blocks,
      Block->BlockSize,
      Block->LastBlock,
      (UINT32)Block->MediaId,
      DiagBlockMbrText (Block),
      (UINT32)Block->Partitions,
      Same
      );
    DiagAddLine (INSTALL_STYLE_NORMAL, "%a", BlockLine);

    AsciiSPrint (
      BlockLine,
      sizeof (BlockLine),
      "  ro=%u rm=%u mp=%u sfs=%u lp=%u dio=%u s0=%02X%02X%02X%02X %a",
      Block->ReadOnly ? 1 : 0,
      Block->Removable ? 1 : 0,
      Block->Present ? 1 : 0,
      Block->HasSfs ? 1 : 0,
      Block->LogicalPartition ? 1 : 0,
      Block->HasDiskIo ? 1 : 0,
      (UINT32)Block->First4[0],
      (UINT32)Block->First4[1],
      (UINT32)Block->First4[2],
      (UINT32)Block->First4[3],
      Block->Producer
      );
    if (AsciiStrLen (BlockLine) <= MENU_COLS) {
      DiagAddLine (INSTALL_STYLE_NORMAL, "%a", BlockLine);
    } else {
      //
      // A device path longer than the page still gets printed in full, on its
      // own line: the producer is the point of the row, so it is never the
      // part that is dropped.
      //
      AsciiSPrint (
        BlockLine,
        sizeof (BlockLine),
        "  ro=%u rm=%u mp=%u sfs=%u lp=%u dio=%u s0=%02X%02X%02X%02X",
        Block->ReadOnly ? 1 : 0,
        Block->Removable ? 1 : 0,
        Block->Present ? 1 : 0,
        Block->HasSfs ? 1 : 0,
        Block->LogicalPartition ? 1 : 0,
        Block->HasDiskIo ? 1 : 0,
        (UINT32)Block->First4[0],
        (UINT32)Block->First4[1],
        (UINT32)Block->First4[2],
        (UINT32)Block->First4[3]
        );
      DiagAddLine (INSTALL_STYLE_NORMAL, "%a", BlockLine);
      DiagAddLine (INSTALL_STYLE_DIM, "    %a", Block->Producer);
    }

    //
    // An unreadable sector 0 keeps its exact EFI_STATUS: EFI_NO_MEDIA means the
    // producer has no medium, DEVICE_ERROR/TIMEOUT means the transport failed.
    // The two point at different code.  A handle with no medium is included:
    // the scan attempts that read precisely so this line can tell an empty
    // slot from a transport that answered wrongly.
    //
    if (!Block->ReadOk &&
        (Block->BlockSize >= 512) && (Block->BlockSize <= sizeof (mDiagSector)))
    {
      DiagAddLine (
        INSTALL_STYLE_WARN,
        "    read: %r (0x%lx)",
        Block->ReadStatus,
        (UINT64)Block->ReadStatus
        );
    }

    if ((Block->Table == 1) && (Block->Partitions != 0)) {
      //
      // Entry 0 of a whole disk's MBR - never a partition handle's LBA 0: a
      // partition's sector 0 is its own boot record, so bytes 446..461 there
      // are cluster data and printing them as an entry would be worse than
      // printing nothing.  A partition handle never reaches here (Table = 3).
      //
      DiagAddLine (
        INSTALL_STYLE_NORMAL,
        "    mbr0: start=%u size=%u type=%02X boot=%02X",
        Block->Part0Start,
        Block->Part0Count,
        (UINT32)Block->Part0Type,
        (UINT32)Block->Part0Boot
        );
    }

    if (Block->Note[0] != '\0') {
      DiagAddLine (INSTALL_STYLE_DIM, "    note: %a", Block->Note);
    }
  }

  for (Index = 0; Index < mDiagMedia.Volumes; Index++) {
    Vol = &mDiagMedia.Vol[Index];
    DiagAddLine (
      INSTALL_STYLE_NORMAL,
      "  vol%d.%d %a \"%a\" %dMiB esp=%d efi=%d boot=%d load=%d",
      (UINT32)Vol->BlockIndex,
      (UINT32)Vol->Partition,
      Vol->Fat32 ? "FAT32" : "FAT16",
      Vol->Label,
      Vol->Bytes >> 20,
      Vol->EspType ? 1 : 0,
      Vol->EfiDir ? 1 : 0,
      Vol->BootDir ? 1 : 0,
      Vol->Loader ? 1 : 0
      );
    if (Vol->Note[0] != '\0') {
      DiagAddLine (INSTALL_STYLE_DIM, "    note: %a", Vol->Note);
    }
  }

  DiagAddLine (INSTALL_STYLE_NORMAL, "  verdict: %a", DiagFallbackVerdict ());
  DiagAddLine (INSTALL_STYLE_DIM,
               "  the fallback only READS: no write, no CMOS, no flash");

  //
  // Page 3: the BIOS INT 13h facts behind the block devices above.  This is
  // the page that tells "the firmware enumerated no volume" apart from "the
  // BIOS does not serve this drive through INT13 at all".
  //
  DiagAddInt13Probe ();
  DiagAddUsbProbe ();
}

#if defined(SSE42HV_BOOTMENU_DIAG_AUTOTEST)
/**
  Test-only: log the complete [D] line list with a tag, without painting and
  without halting.  The USB-native autotest uses it before the [U] claim and
  then ShowDiagnostics() after it, so a single COM1 capture carries the media
  page under both producers.  Never part of a shipped build.
**/
STATIC
VOID
DiagLogSnapshot (
  IN CONST CHAR8  *Tag
  )
{
  UINTN  Index;

  DiagGatherMedia ();
  DiagBuildLines ();
  LogLine (
    "SSE42HV-BOOTMENU: diag-snapshot %a begin lines=%d",
    Tag,
    (UINT32)mDiagLineCount
    );
  for (Index = 0; Index < mDiagLineCount; Index++) {
    LogLine ("SSE42HV-BOOTMENU: diag-snapshot %a line=%a", Tag, mDiagLines[Index]);
  }

  LogLine ("SSE42HV-BOOTMENU: diag-snapshot %a end", Tag);
  //
  // Bochs' `com1: mode=file` is libc-buffered: when the guest halts and the
  // probe kills the emulator, the last partial buffer is lost.  The padding
  // pushes the lines above past a buffer boundary so the COM1 capture really
  // contains them before the stop marker is seen.  Test-only, harmless.
  //
  for (Index = 0; Index < 96; Index++) {
    LogLine ("SSE42HV-BOOTMENU: diag-snapshot %a flush-pad=%d", Tag, (UINT32)Index);
  }
}
#endif

/**
  Ask before opening the one-way door.  Nothing is touched until [Y].
**/
STATIC
BOOLEAN
ConfirmUsbNative (
  VOID
  )
{
  EFI_INPUT_KEY  Key;
  BOOLEAN        Yes;

  InstallScreenReset ();
  InstallLine (0, INSTALL_STYLE_HEADER, "NATIVE USB - one-way door for this boot");
  InstallLine (2, INSTALL_STYLE_WARN,
               "This takes the USB controllers from the BIOS and stops its USB emulation.");
  InstallLine (3, INSTALL_STYLE_WARN,
               "INT 13h USB reads stop at that moment; that is how the emulation works.");
  InstallLine (4, INSTALL_STYLE_NORMAL,
               "Reached with [U] on the boot menu; [D] lists the handles it adds.");
  InstallLine (5, INSTALL_STYLE_NORMAL,
               "Use it to enumerate a volume the BIOS did not expose (e.g. an ICH7 UHCI stick).");
  InstallLine (6, INSTALL_STYLE_NORMAL,
               "Recovery is a REBOOT: POST restores the BIOS emulation. There is no runtime undo.");
  InstallLine (8, INSTALL_STYLE_KEY,
               "Press [Y] to claim the controllers, any other key cancels.");
  InstallPaint ();

  Yes = FALSE;
  if (WaitForKey (30000, &Key) &&
      ((Key.UnicodeChar == L'y') || (Key.UnicodeChar == L'Y')))
  {
    Yes = TRUE;
  }

  LogLine ("SSE42HV-BOOTMENU: USB native confirmation %a", Yes ? "accepted" : "cancelled");
  return Yes;
}

/**
  The native attempt itself.  Everything the operator needs to know is logged
  before the first write, because after the EHCI ownership handoff the BIOS's
  INT 13h USB path is dead: if no volume appears the only recovery is a reboot,
  and the message says exactly that.
**/
STATIC
VOID
UsbNativeClaimAndRescan (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Controllers;
  UINTN       BeforeBlocks;
  UINTN       BeforeVolumes;
  UINTN       AfterBlocks;
  UINTN       AfterVolumes;
  UINTN       NewBlocks;
  EFI_HANDLE  BeforeBlockIo[32];
  UINTN       BeforeBlockCount;
  SSE42HV_USB_CONNECT_REPORT  ConnectReport;

  Controllers      = 0;
  BeforeBlocks     = 0;
  BeforeVolumes    = 0;
  AfterBlocks      = 0;
  AfterVolumes     = 0;
  NewBlocks        = 0;
  BeforeBlockCount = 0;
  ZeroMem (&ConnectReport, sizeof (ConnectReport));

  DiagGatherMedia ();
  //
  // Snapshot the BIOS view while it is still readable.  This is the record the
  // page uses for the Int13 blocks after the claim has killed that path.
  //
  CopyMem (&mDiagPreClaim, &mDiagMedia, sizeof (mDiagPreClaim));
  mDiagPreClaimValid = TRUE;
  BeforeBlocks  = (UINTN)mDiagMedia.BlockHandles;
  BeforeVolumes = (UINTN)mDiagMedia.OpenedCount;
  //
  // The INT 13h block driver's handles are not removed when the BIOS
  // emulation stops, so a plain "is there a block device" test after the
  // claim would pass on the stale handle.  Snapshot them and count the ones
  // that appear afterwards: only those are the native stack's.
  //
  BeforeBlockCount = Sse42HvUsbSnapshotBlockIo (BeforeBlockIo, ARRAY_SIZE (BeforeBlockIo));

  LogLine (
    "SSE42HV-BOOTMENU: USB native begin - claiming the controllers; the BIOS USB emulation (and INT13 USB) stops now"
    );

  Status = Sse42HvUsbNativeClaim (&Controllers, &ConnectReport);
  LogLine (
    "SSE42HV-BOOTMENU: USB native claim status=%r controllers=%d",
    Status,
    (UINT32)Controllers
    );

  if (!EFI_ERROR (Status)) {
    //
    // The connect-until-stable loop is the part that offers the UsbIo
    // children the host-controller bind created to UsbMassStorageDxe, and
    // then the BlockIo/partition/file-system children to their drivers.  A
    // bound hit is a named failure: it says the loop stopped making progress
    // and how much it had found, instead of leaving the menu to spin.
    //
    if (ConnectReport.Stable) {
      LogLine (
        "SSE42HV-BOOTMENU: USB connect-until-stable ok passes=%d usbio=%d blockio=%d",
        (UINT32)ConnectReport.Passes,
        (UINT32)ConnectReport.UsbIoHandles,
        (UINT32)ConnectReport.BlockIoHandles
        );
    } else {
      LogLine (
        "SSE42HV-BOOTMENU: USB connect-until-stable FAILED (EFI_TIMEOUT) after %d passes "
        "usbio=%d blockio=%d - the handle set never stopped growing",
        (UINT32)ConnectReport.Passes,
        (UINT32)ConnectReport.UsbIoHandles,
        (UINT32)ConnectReport.BlockIoHandles
        );
    }
  }

  if (EFI_ERROR (Status)) {
    if (Status == EFI_NOT_FOUND) {
      LogLine ("SSE42HV-BOOTMENU: USB native FAILED - no USB host controller on PCI");
      SetMessage ("Native USB: no USB host controller on PCI - nothing to claim.");
    } else {
      LogLine ("SSE42HV-BOOTMENU: USB native FAILED - policy install returned %r", Status);
      SetMessage ("Native USB: policy install failed (%r). Nothing was changed.", Status);
    }

    return;
  }

  //
  // The claim succeeded: from here on every Int13 BlockIo read goes through a
  // BIOS path whose USB owner is gone.  Switch the media gather to the cached
  // pre-claim record for those handles BEFORE the next gather (the rescan and
  // EnumerateEntries below both gather).
  //
  mDiagNativeClaimed = TRUE;

  RescanDevicesAndVolumes ();
  EnumerateEntries ();
  DiagGatherMedia ();

  AfterBlocks  = (UINTN)mDiagMedia.BlockHandles;
  AfterVolumes = (UINTN)mDiagMedia.OpenedCount;
  NewBlocks    = Sse42HvUsbCountNewBlockIo (BeforeBlockIo, BeforeBlockCount);

  LogLine (
    "SSE42HV-BOOTMENU: USB native result blocks %d->%d new_blocks=%d volumes %d->%d entries=%d",
    (UINT32)BeforeBlocks,
    (UINT32)AfterBlocks,
    (UINT32)NewBlocks,
    (UINT32)BeforeVolumes,
    (UINT32)AfterVolumes,
    (UINT32)mEntryCount
    );

  if ((NewBlocks == 0) || (AfterVolumes == 0)) {
    LogLine (
      "SSE42HV-BOOTMENU: USB native FAILED - the native stack published no volume; "
      "the BIOS USB emulation is gone for this boot - REBOOT to restore it"
      );
    SetMessage ("Native USB found no volume. REBOOT to restore the BIOS USB emulation.");
  } else {
    LogLine (
      "SSE42HV-BOOTMENU: USB native OK - native mass storage published %d block(s), %d volume(s)",
      (UINT32)AfterBlocks,
      (UINT32)AfterVolumes
      );
    SetMessage (
      "Native USB active: %d volume(s); BIOS USB emulation OFF for this boot.",
      (UINT32)AfterVolumes
      );
  }
}

/**
  The detail screen: D on the menu.  Read-only, paged, and usable while the
  hypervisor is not active or the media list is empty - which is exactly when
  the two verdicts need explaining.

  It paints in WHATEVER MODE THE MENU IS IN.  The rows are built once and go
  through InstallPaint(), the installer's own painter, which is also what the
  settings, install and [U] screens use: InstallPaintGfx() when a GOP/VBE mode
  is up, InstallPaintText() for the 80x25 console.  It used to end the
  graphics mode first and paint the text buffer only; on a board whose menu is
  drawn on the VBE framebuffer that put the whole screen where nobody looks
  (the text buffer is not scanned out), so the screen "did not appear" while
  the medium was being read.  Ending the mode is also not a reliable way back:
  Sse42HvBootGfxBegin() deliberately does not change a graphics mode that a
  previous boot stage left up, and Sse42HvBootGfxEnd() has nothing to restore
  in that case.
**/
STATIC
VOID
ShowDiagnostics (
  VOID
  )
{
  EFI_INPUT_KEY  Key;
  BOOLEAN        Got;
  UINTN          Page;
  UINTN          Pages;
  UINTN          Row;
  UINTN          Index;

  //
  // Refresh the media half: a rescan may have happened since the menu was
  // painted, and the point of the screen is to show what the firmware has now.
  // The CPU/MSR facts cannot change; they were read once at boot.  The
  // driver's refusal record is re-read too (it lives in runtime pool the
  // driver allocated, so it is still there after the image unload).
  //
  DiagGatherDriverRefusal ();
  DiagGatherMedia ();
  DiagBuildLines ();

  Pages = (mDiagLineCount + (MENU_DIAG_PAGE_ROWS - 1)) / MENU_DIAG_PAGE_ROWS;
  if (Pages == 0) {
    Pages = 1;
  }

  LogLine (
    "SSE42HV-BOOTMENU: diag screen begin pages=%d lines=%d",
    (UINT32)Pages, (UINT32)mDiagLineCount
    );

  for (Page = 0; Page < Pages; Page++) {
    InstallScreenReset ();
    InstallLine (0, INSTALL_STYLE_HEADER,
                 "Sse42Hv DIAGNOSTICS  page %d of %d  -  read-only",
                 (UINT32)(Page + 1), (UINT32)Pages);

    for (Row = 0; Row < MENU_DIAG_PAGE_ROWS; Row++) {
      Index = Page * MENU_DIAG_PAGE_ROWS + Row;
      if (Index >= mDiagLineCount) {
        break;
      }

      InstallLine (1 + Row, mDiagLineStyle[Index], "%a", mDiagLines[Index]);
    }

    InstallLine (ROW_STATUS, INSTALL_STYLE_KEY,
                 "  [Any key] next page   [Esc] back to the menu");
    InstallLine (ROW_COPYRIGHT, INSTALL_STYLE_DIM,
                 "  rdmsr 0x3A, CPUID, handles, block reads - no writes, no CMOS, no flash");
    InstallCentered (ROW_SUPPORT, SSE42HV_COPYRIGHT_LINE, INSTALL_STYLE_DIM);
    InstallPaint ();

    LogLine (
      "SSE42HV-BOOTMENU: diag screen page=%d of=%d",
      (UINT32)(Page + 1), (UINT32)Pages
      );

#if defined(SSE42HV_BOOTMENU_DIAG_AUTOTEST)
    //
    // TEST ONLY: this firmware's console does not accept injected keys, so the
    // screen is photographed from the marker stream instead.  Every line the
    // page shows is logged verbatim, which is also how a headless arm checks
    // that no row was truncated by the 79-column model.
    //
    for (Index = 0; Index < mDiagLineCount; Index++) {
      LogLine ("SSE42HV-BOOTMENU: diag-screen line=%a", mDiagLines[Index]);
    }

    Got = TRUE;
    (VOID)Got;
    Key.ScanCode    = 0;
    Key.UnicodeChar = 0;
#else
    do {
      Got = WaitForKey (1000, &Key);
    } while (!Got);
#endif

    if (Key.ScanCode == SCAN_ESC) {
      break;
    }
  }

  LogLine ("SSE42HV-BOOTMENU: diag screen end");

#if defined(SSE42HV_BOOTMENU_DIAG_AUTOTEST)
  LogLine (
    "SSE42HV-BOOTMENU: diag-autotest PASS pages=%d lines=%d",
    (UINT32)Pages, (UINT32)mDiagLineCount
    );
  CpuDeadLoop ();
#endif
}

#if defined(SSE42HV_BOOTMENU_INSTALL_AUTOTEST)
/**
  Test-only: run the install (or the uninstall) with no keyboard at all, so a
  Bochs run can prove the write path and the read-back.  NEVER part of a
  shipped image - the shipped build does not define this macro, and the release
  probe asserts that the screen it boots has no autotest.

  Mode 1 = install on the first installable disk, 2 = uninstall, 3 = verify,
  4 = verify, repair, verify again (the content-mismatch arm: the target's ESP
  file has been rewritten with different bytes of the same size, so mode 4's
  first verify must report ESP files differ, the repair must rewrite it, and
  its second verify must report healthy).
**/
STATIC
VOID
InstallAutotest (
  VOID
  )
{
  INSTALL_RESULT  Result;
  CHAR8           Buffer[INSTALL_DETAIL_CHARS];
  UINTN           Index;
  UINTN           Target;

  InstallSetSelfVolume ((mSelfImage != NULL) ? mSelfImage->DeviceHandle : NULL);
  LogLine ("SSE42HV-INSTALL: autotest begin mode=%d", SSE42HV_BOOTMENU_INSTALL_AUTOTEST);

  InstallScan (mInstallDisks, INSTALL_MAX_DISKS, &mInstallCount);
  for (Index = 0; Index < mInstallCount; Index++) {
    InstallDescribe (&mInstallDisks[Index], Index, Buffer, sizeof (Buffer));
    LogLine ("SSE42HV-INSTALL: autotest scan %a", Buffer);
  }

  Target = INSTALL_MAX_DISKS;
  for (Index = 0; Index < mInstallCount; Index++) {
    if (mInstallDisks[Index].Verdict != InstallVerdictNotInstallable) {
      Target = Index;
      break;
    }
  }

  if (Target == INSTALL_MAX_DISKS) {
    LogLine ("SSE42HV-INSTALL: autotest no installable disk");
    LogLine ("SSE42HV-INSTALL: autotest done");
    CpuDeadLoop ();
  }

  mInstallSelected = Target;

  //
  // Paint the same table/detail screen the interactive `A` screen shows, so
  // the autotest's COM1 capture proves the rendered verdict, the file terms
  // and the UEFI field, not only the log strings behind them.
  //
  InstallBuildScreen ();
  InstallPaint ();
  LogLine ("SSE42HV-INSTALL: autotest table painted");

#if SSE42HV_BOOTMENU_INSTALL_AUTOTEST == 3
  InstallVerifyOnly (&mInstallDisks[Target], &Result);
  LogLine ("SSE42HV-INSTALL: autotest verify verdict=%a verified=%d bytes=%ld tsc=%ld ms=%u detail=%a",
           InstallVerdictName (mInstallDisks[Target].Verdict), Result.Verified,
           Result.CompareBytes, Result.VerifyTsc, Result.VerifyMs, Result.Detail);
#elif SSE42HV_BOOTMENU_INSTALL_AUTOTEST == 4
  {
    INSTALL_RESULT  RepairResult;
    INSTALL_RESULT  VerifyResult;

    InstallVerifyOnly (&mInstallDisks[Target], &Result);
    LogLine ("SSE42HV-INSTALL: autotest verify-before-repair verdict=%a verified=%d bytes=%ld tsc=%ld ms=%u detail=%a",
             InstallVerdictName (mInstallDisks[Target].Verdict), Result.Verified,
             Result.CompareBytes, Result.VerifyTsc, Result.VerifyMs, Result.Detail);

    ZeroMem (&RepairResult, sizeof (RepairResult));
    (VOID)InstallApply (&mInstallDisks[Target], &RepairResult);
    LogLine ("SSE42HV-INSTALL: autotest repair verified=%d files=%d unchanged=%d detail=%a",
             RepairResult.Verified, (UINT32)RepairResult.FilesWritten,
             (UINT32)RepairResult.FilesUnchanged, RepairResult.Detail);

    InstallVerifyOnly (&mInstallDisks[Target], &VerifyResult);
    LogLine ("SSE42HV-INSTALL: autotest verify-after-repair verdict=%a verified=%d bytes=%ld tsc=%ld ms=%u detail=%a",
             InstallVerdictName (mInstallDisks[Target].Verdict), VerifyResult.Verified,
             VerifyResult.CompareBytes, VerifyResult.VerifyTsc, VerifyResult.VerifyMs,
             VerifyResult.Detail);

    CopyMem (&Result, &RepairResult, sizeof (Result));
  }
#elif SSE42HV_BOOTMENU_INSTALL_AUTOTEST == 2
  (VOID)InstallUninstall (&mInstallDisks[Target], &Result);
  LogLine ("SSE42HV-INSTALL: autotest uninstall restored_mbr=%d restored_vbr=%d files=%d detail=%a",
           Result.RestoredMbr, Result.RestoredVbr, (UINT32)Result.FilesRestored, Result.Detail);
#else
  (VOID)InstallApply (&mInstallDisks[Target], &Result);
  LogLine ("SSE42HV-INSTALL: autotest install verified=%d stage1=%d vbr=%d files=%d detail=%a",
           Result.Verified, Result.Stage1Written, Result.VbrWritten,
           (UINT32)Result.FilesWritten, Result.Detail);
#endif

  InstallDescribe (&mInstallDisks[Target], Target, Buffer, sizeof (Buffer));
  LogLine ("SSE42HV-INSTALL: autotest after %a", Buffer);

  InstallBuildResult (TRUE, "AUTOTEST", &Result, &mInstallDisks[Target]);
  InstallPaint ();
  LogLine ("SSE42HV-INSTALL: autotest done");
  CpuDeadLoop ();
}
#endif

#if defined(SSE42HV_BOOTMENU_CONFIG_AUTOTEST)
/**
  Test-only: prove the configuration round trip with no keyboard, so a Bochs
  run can write the file, and a second run on the same image can show it
  restored.  The mode is chosen by what the medium holds:

    * no file - write Timeout=4 / DefaultEntry=2 through the same ConfigSave()
      the settings screen uses, then halt;
    * a file  - log what was parsed and require exactly those values, then halt.

  Never part of a shipped image: the macro is only set by a test build, and the
  release probe asserts the shipped menu has no autotest (see
  hw/install/README.md).
**/
STATIC
VOID
ConfigAutotest (
  VOID
  )
{
  EFI_STATUS  Status;
  BOOLEAN     Saved;
  BOOLEAN     Passed;

  LogLine (
    "SSE42HV-BOOTMENU: config-autotest begin loaded=%d timeout=%d default=%s entries=%d "
    "resolved=%d",
    mConfigLoaded, (UINT32)mConfigTimeout, mConfigDefaultText,
    (UINT32)mEntryCount, (UINT32)mConfigDefaultIndex
    );

  if (!mConfigLoaded) {
    //
    // First prove the fail-open contract on this very medium: plant a file with
    // an unparsable value, an empty value and an unknown key, re-load it, and
    // require the defaults to survive.  Nothing on this path may stop a boot.
    //
    static CONST CHAR8  Broken[] =
      "# planted by the configuration autotest\n"
      "Timeout=banana\n"
      "DefaultEntry=\n"
      "Bogus=1\n";

    EFI_STATUS  BrokenStatus;

    BrokenStatus = ConfigStoreRaw (Broken, sizeof (Broken) - 1);
    LogLine ("SSE42HV-BOOTMENU: config-autotest broken-file write status=%r", BrokenStatus);
    if (!EFI_ERROR (BrokenStatus)) {
      ConfigLoad ();
      if ((mConfigTimeout != MENU_TIMEOUT_SECS) || (StrCmp (mConfigDefaultText, L"1") != 0)) {
        LogLine (
          "SSE42HV-BOOTMENU: config-autotest FAILED - a broken file changed the effective "
          "settings (timeout=%d default=%s)",
          (UINT32)mConfigTimeout, mConfigDefaultText
          );
        LogLine ("SSE42HV-BOOTMENU: config-autotest done");
        CpuDeadLoop ();
      }

      LogLine ("SSE42HV-BOOTMENU: config-autotest PASS (broken file ignored, defaults kept)");
    }

    mConfigTimeout      = 4;
    mConfigDefaultIndex = 2;
    mConfigLoaded       = FALSE;
    UnicodeSPrint (mConfigDefaultText, sizeof (mConfigDefaultText), L"2");
    SettingsSyncDefaultText ();
    Saved = ConfigSave (&Status);
    LogLine (
      "SSE42HV-BOOTMENU: config-autotest first run: wrote timeout=%d default=%s saved=%d status=%r",
      (UINT32)mConfigTimeout, mConfigDefaultText, Saved, Status
      );
    if (!Saved) {
      LogLine ("SSE42HV-BOOTMENU: config-autotest FAILED - the write path did not succeed");
      LogLine ("SSE42HV-BOOTMENU: config-autotest done");
      CpuDeadLoop ();
    }

    LogLine ("SSE42HV-BOOTMENU: config-autotest PASS (file created)");
  } else {
    Passed = (BOOLEAN)((mConfigTimeout == 4) && (StrCmp (mConfigDefaultText, L"2") == 0));
    LogLine (
      "SSE42HV-BOOTMENU: config-autotest second run: restored timeout=%d default=%s -> %a",
      (UINT32)mConfigTimeout, mConfigDefaultText, Passed ? "PASS" : "FAILED"
      );
    if (!Passed) {
      LogLine (
        "SSE42HV-BOOTMENU: config-autotest FAILED - expected timeout=4 default=2, got timeout=%d default=%s",
        (UINT32)mConfigTimeout, mConfigDefaultText
        );
    }
  }

  LogLine ("SSE42HV-BOOTMENU: config-autotest done");
  CpuDeadLoop ();
}
#endif

#if defined(SSE42HV_BOOTMENU_NVF_AUTOTEST)
//
// Test-only: DUET's \EFIVAR.BIN persistence, exercised exactly as
// DuetPkg/NvTest does it (a boot-services counter plus a counter written after
// ExitBootServices and flushed by the ResetSystem() hook).  This is the arm
// the revert brief asked for and master did not have: it fails when the
// block device under FSVariable is read-only, because the boot-time discovery
// stops before it can find the store.
//
// Three boots on the same image, target 2:
//   1. NvRtBoots=1 by boot services; NvRtCount absent; EBS; runtime writes 1;
//      ResetSystem -> the raw ATA flush.
//   2. NvRtCount FOUND=1; NvRtBoots=2; EBS; runtime writes 2; reset.
//   3. NvRtCount=2 -> PROVEN, then halt.
//
// Never part of a shipped image (the macro is only set by the NVF gate).
//
STATIC EFI_GUID  mNvfTestGuid = {
  0x5A7E118B, 0x1234, 0x4E56, { 0x9A, 0x00, 0x00, 0x00, 0x5E, 0x42, 0xA0, 0x01 }
};

STATIC UINT64
NvfParseDec (
  IN CONST UINT8  *Data,
  IN UINTN        Size
  )
{
  UINT64  Value;
  UINTN   Index;

  Value = 0;
  for (Index = 0; Index < Size && Data[Index] >= '0' && Data[Index] <= '9'; Index++) {
    Value = Value * 10 + (Data[Index] - '0');
  }
  return Value;
}

STATIC UINTN
NvfFormatDec (
  IN  UINT64  Value,
  OUT UINT8   *Buffer,
  IN  UINTN   BufferSize
  )
{
  CHAR8  Tmp[24];
  UINTN  Count;
  UINTN  Size;

  Count = 0;
  if (Value == 0) {
    Tmp[Count++] = '0';
  }
  while (Value != 0 && Count < sizeof (Tmp)) {
    Tmp[Count++] = (CHAR8)('0' + (Value % 10));
    Value /= 10;
  }
  Size = 0;
  while (Count != 0 && Size < BufferSize) {
    Buffer[Size++] = (UINT8)Tmp[--Count];
  }
  return Size;
}

STATIC
VOID
NvfAutotest (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Buffer[16];
  UINTN       Size;
  UINT64      Boots;
  UINT64      Count;
  UINT32      Attributes;
  UINTN       Target;
  UINTN       MapSize;
  UINTN       MapKey;
  UINTN       DescriptorSize;
  UINT32      DescriptorVersion;
  UINTN       Retry;
  VOID        *Map;

  Target = (UINTN)(SSE42HV_BOOTMENU_NVF_AUTOTEST);
  if (Target < 2) {
    Target = 2;
  }

  LogLine ("NVTEST: ===== NVTest start =====");
  LogLine ("NVTEST: mode = runtime flush test, target count = %d", (UINT32)Target);

  //
  // Boot-services counter: the ordinary FSVariable write-through path.
  //
  Size = sizeof (Buffer);
  ZeroMem (Buffer, sizeof (Buffer));
  Status = gRT->GetVariable (L"NvRtBoots", &mNvfTestGuid, &Attributes, &Size, Buffer);
  Boots  = (Status == EFI_SUCCESS) ? NvfParseDec (Buffer, Size) : 0;
  Boots++;
  Size   = NvfFormatDec (Boots, Buffer, sizeof (Buffer));
  Status = gRT->SetVariable (
                   L"NvRtBoots",
                   &mNvfTestGuid,
                   EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS |
                   EFI_VARIABLE_RUNTIME_ACCESS,
                   Size,
                   Buffer
                   );
  LogLine ("NVTEST: boot (boot-services write) number = %d", (UINT32)Boots);
  LogLine ("NVTEST: SetVariable(NvRtBoots) at boot services status = %d", (UINT32)Status);

  //
  // Runtime counter: only ever written after ExitBootServices().
  //
  Size = sizeof (Buffer);
  ZeroMem (Buffer, sizeof (Buffer));
  Status = gRT->GetVariable (L"NvRtCount", &mNvfTestGuid, &Attributes, &Size, Buffer);
  if (Status == EFI_NOT_FOUND) {
    Count = 0;
    LogLine ("NVTEST: NvRtCount ABSENT (no runtime flush has persisted yet)");
  } else if (EFI_ERROR (Status)) {
    Count = 0;
    LogLine ("NVTEST: NvRtCount GetVariable FAILED status=%d", (UINT32)Status);
  } else {
    Count = NvfParseDec (Buffer, Size);
    LogLine ("NVTEST: NvRtCount FOUND from a previous runtime write = %d", (UINT32)Count);
  }

  if (Count >= Target) {
    LogLine (
      "NVTEST: PROVEN: a variable written after ExitBootServices survived a cold reset = %d",
      (UINT32)Count
      );
    LogLine ("NVTEST: ===== NVTest runtime-flush done =====");
    CpuDeadLoop ();
  }

  LogLine (
    "NVTEST: will ExitBootServices, write NvRtCount at runtime, then ResetSystem(EfiResetCold) = %d",
    (UINT32)(Count + 1)
    );

  //
  // Leave boot services.  The memory map can change between GetMemoryMap()
  // and ExitBootServices(), so retry as the specification requires.
  //
  MapSize = 0;
  Map     = NULL;
  Status  = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescriptorSize, &DescriptorVersion);
  if (Status != EFI_BUFFER_TOO_SMALL) {
    LogLine ("NVTEST: GetMemoryMap FAILED status=%d", (UINT32)Status);
    CpuDeadLoop ();
  }
  MapSize += 8 * DescriptorSize;
  Map      = AllocatePool (MapSize);
  if (Map == NULL) {
    LogLine ("NVTEST: memory map allocation FAILED");
    CpuDeadLoop ();
  }
  for (Retry = 0; Retry < 8; Retry++) {
    Status = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescriptorSize, &DescriptorVersion);
    if (EFI_ERROR (Status)) {
      break;
    }
    Status = gBS->ExitBootServices (gImageHandle, MapKey);
    if (!EFI_ERROR (Status)) {
      break;
    }
  }
  if (EFI_ERROR (Status)) {
    LogLine ("NVTEST: ExitBootServices FAILED status=%d", (UINT32)Status);
    CpuDeadLoop ();
  }

  //
  // Runtime phase.  LogLine() is COM1 only (raw port I/O), so it is legal
  // here; the console is gone and nothing in this path touches boot services.
  //
  LogLine ("NVTEST: at runtime (boot services gone), SetVariable(NvRtCount) next");
  Size = sizeof (Buffer);
  ZeroMem (Buffer, sizeof (Buffer));
  Status = gRT->GetVariable (L"NvRtCount", &mNvfTestGuid, &Attributes, &Size, Buffer);
  Count  = (Status == EFI_SUCCESS) ? NvfParseDec (Buffer, Size) : 0;

  Size   = NvfFormatDec (Count + 1, Buffer, sizeof (Buffer));
  Status = gRT->SetVariable (
                   L"NvRtCount",
                   &mNvfTestGuid,
                   EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS |
                   EFI_VARIABLE_RUNTIME_ACCESS,
                   Size,
                   Buffer
                   );
  LogLine ("NVTEST: runtime SetVariable(NvRtCount) status = %d", (UINT32)Status);

  Size = sizeof (Buffer);
  ZeroMem (Buffer, sizeof (Buffer));
  Status = gRT->GetVariable (L"NvRtCount", &mNvfTestGuid, &Attributes, &Size, Buffer);
  LogLine (
    "NVTEST: runtime readback status = %d, value = %d (RAM copy; set, not written)",
    (UINT32)Status, (UINT32)NvfParseDec (Buffer, Size)
    );

  LogLine ("NVTEST: runtime calling ResetSystem(EfiResetCold)");
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);

  LogLine ("NVTEST: ResetSystem returned - reset service unavailable?");
  CpuDeadLoop ();
}
#endif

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
    SetMessage ("Boot failed: no device path for the selection");
    return EFI_OUT_OF_RESOURCES;
  }

  Image  = NULL;
  Status = gBS->LoadImage (FALSE, mImageHandle, DevicePath, NULL, 0, &Image);
  FreePool (DevicePath);

  if (EFI_ERROR (Status)) {
    LogLine ("SSE42HV-BOOTMENU: boot FAILED - LoadImage %r", Status);
    SetMessage ("Boot failed: LoadImage returned %r", Status);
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
  SetMessage ("Boot returned %r - the loader did not take over", Status);

  return Status;
}

/**
  Try one entry.

  The graphics mode is left first: a UEFI loader draws on the firmware's
  console, and leaving a VBE mode set would make that console invisible.  If
  the loader returns (it did not take the machine over) the graphical page is
  re-established, or the text console is used when the mode cannot be set
  again - the menu keeps working either way.
**/
STATIC
VOID
BootSelected (
  IN MENU_ENTRY  *Entry
  )
{
  BOOLEAN  WasGraphical;

  WasGraphical = Sse42HvBootGfxActive ();
  if (WasGraphical) {
    Sse42HvBootGfxEnd ();
    ClearScreenBoth ();
  }

  (VOID)BootEntry (Entry);

  if (WasGraphical) {
    if (!Sse42HvBootGfxBegin ()) {
      ClearScreenBoth ();
    }
  }
}

/**
  The cause the gate quotes: the driver's own StageName when it published a
  refusal record, the CPU/MSR sentence otherwise.  The record is the deliverable
  on a board with no serial port, so it wins over every generic form.
**/
STATIC
CONST CHAR8 *
GateRefusalCause (
  VOID
  )
{
  if (mDiagRefusalSeen && (mDiagRefusal != NULL) &&
      (mDiagRefusal->StageName[0] != '\0'))
  {
    return mDiagRefusal->StageName;
  }

  if (mDiagCauseText[0] != '\0') {
    return mDiagCauseText;
  }

  return "the hypervisor did not install";
}

/**
  Log one gate refusal with the action that replaces it.  Deliberately one
  line for the cause and one for the driver's sentence: the DEBUG transport is
  bounded, and truncating the reason would defeat the point of the record.
**/
STATIC
VOID
GateLogRefusal (
  IN CONST CHAR8  *What,
  IN UINTN        EntryIndex
  )
{
  LogLine (
    "SSE42HV-BOOTMENU: GATE: %a entry %d - HYPERVISOR REFUSED: %a",
    What,
    (UINT32)(EntryIndex + 1),
    GateRefusalCause ()
    );

  if (mDiagRefusalSeen && (mDiagRefusal != NULL)) {
    LogLine (
      "SSE42HV-BOOTMENU: GATE: the driver's reason: %a",
      mDiagRefusal->Detail
      );
  }

  LogLine (
    "SSE42HV-BOOTMENU: GATE: a guest is only started after a deliberate "
    "override - press [O] to arm it, then [Y] to confirm"
    );
}

/**
  Arm (or keep disarmed) the boot countdown.  One place, because the rule is a
  contract: the timer starts only when the list has something to select, and
  every path that returns to the key loop restarts it.  A list that became
  non-empty through [R] or [U] starts it here; a list that became empty stops
  it.
**/
STATIC
VOID
MenuArmCountdown (
  VOID
  )
{
  mCountdown = (mEntryCount == 0) ? 0 : mConfigTimeout;
}

/**
  The menu loop.  Returns only after the firmware's console is gone; normally a
  loader takes the machine over.  An empty media list, an expired countdown and
  a hypervisor that refused all leave the loop RUNNING: v60 removed the last
  terminal state, because every one of those conditions can be changed by the
  operator (plug a medium in, press R, fix the BIOS setting and reboot) and a
  dead-loop cannot see the change.

  The countdown semantics, fixed 2026-12-11 after the board round:

    * it is armed only when the entry list is non-empty; an empty list is an
      instruction, never a deadline;
    * every key restarts it, cursor movement included, and the status row is
      repainted at once so the operator can see the reset;
    * it counts REAL seconds: WaitForKey(1000) is one timer period of ten
      100 ms slices, and gBS->SetTimer takes 100 ns units (the old code passed
      10 ms, so the 10 s countdown expired in about one second);
    * it can never fire while anything is still populating: enumeration runs to
      completion before this function is entered, and the page says so while it
      runs.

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
  UINTN          Auto;

  //
  // The countdown is ARMED ONLY WHEN THERE IS SOMETHING TO BOOT.  The board's
  // screen showed the menu, an empty list, and a timer that expired anyway;
  // when the entries finally appeared a few seconds later the timer was already
  // spent and it booted one by itself.  An empty list is an instruction, not a
  // deadline: mCountdown stays 0 (disarmed) until entries exist.
  //
  MenuArmCountdown ();
  Repaint    = TRUE;

  if (mEntryCount == 0) {
    //
    // The list is empty at menu entry, so the boot timer never runs.  The
    // instruction is on screen and the headless marker is emitted here, once:
    // it keeps the name the release probe asserts, and it is emitted up front
    // precisely because there is no expiry to wait for.
    //
    if ((mDiagMedia.OpenedCount != 0) || (mDiagMedia.Volumes != 0) ||
        (mDiagMedia.SfsHandles != 0))
    {
      LogLine (
        "SSE42HV-BOOTMENU: no bootable media - the timeout expired with nothing bootable; "
        "volumes_opened=%d fat_volumes=%d sfs_handles=%d entries=0; "
        "the timer was NOT armed (nothing to boot); the menu stays up and waits for a key "
        "(R re-walks, S/A/D still work)",
        (UINT32) mDiagMedia.OpenedCount,
        (UINT32) mDiagMedia.Volumes,
        (UINT32) mDiagMedia.SfsHandles
        );
      SetMessage ("%a", DiagEmptyStatus ());
    } else {
      LogLine (
        "SSE42HV-BOOTMENU: no bootable media - the timeout expired with no storage volume; "
        "the timer was NOT armed (nothing to boot); the menu stays up and waits for a key "
        "(R re-walks, S/A/D still work)"
        );
      SetMessage ("No media found - reboot with the medium inserted (R re-walks only)");
    }

    LogLine (
      "SSE42HV-BOOTMENU: menu ready entries=0 timeout=%d - the countdown is disarmed",
      (UINT32) mConfigTimeout
      );
  } else {
    LogLine (
      "SSE42HV-BOOTMENU: menu ready entries=%d timeout=%d - the countdown starts now",
      (UINT32) mEntryCount,
      (UINT32) mConfigTimeout
      );
  }

  for ( ; ; ) {
    if (Repaint) {
      PaintMenu ();
      Repaint = FALSE;
    }

    //
    // One second per iteration, and the wait returns early on a key.  The
    // 10 x 100 ms loop this replaces was coupled to the timer's unit and ran
    // ten times too fast once that unit was wrong.
    //
    GotKey = WaitForKey (1000, &Key);

    if (!GotKey) {
      //
      // Timeout 0 (the configuration file's value, or the settings screen's)
      // means "wait for a key": the menu stays up and never boots on its own.
      // An empty list or a disarmed timer is the same answer.
      //
      if ((mConfigTimeout == 0) || (mCountdown == 0) || (mEntryCount == 0)) {
        continue;
      }

      mCountdown--;
      PaintStatusRow ();
      LogLine (
        "SSE42HV-BOOTMENU: timer %d s at %dms%a",
        (UINT32) mCountdown,
        (UINT32) MenuClockMs (),
        (mCountdown == 0) ? " - expiring" : ""
        );
      if (mCountdown > 0) {
        continue;
      }

      if (mEntryCount == 0) {
        //
        // v60 (first real-hardware boot): an empty list is NOT a terminal
        // state.  The board showed `Halted: no bootable EFI media` and needed
        // a reset to try the stick again, which is exactly backwards: the
        // whole point of the rescan (R/Esc) is to let the operator plug a
        // medium in and look again.  The old code dead-looped here, so the
        // one branch that could still help - the key loop - was unreachable.
        //
        // The instruction is on screen (the status line) and this line is the
        // marker a headless arm asserts on: it is printed exactly where the
        // halt used to be, so a regression to a halt cannot pass.
        //
        if ((mDiagMedia.OpenedCount != 0) || (mDiagMedia.Volumes != 0) ||
            (mDiagMedia.SfsHandles != 0))
        {
          //
          // A volume WAS enumerated, it simply has no bootable entry other
          // than this menu itself.  The old line said "No media found", which
          // reads as "INT13 enumeration failed" and sent a real-hardware
          // investigation after the block driver when the driver had in fact
          // worked.  Name the volume count and use the specific sentence.
          //
          LogLine (
            "SSE42HV-BOOTMENU: no bootable media - the timeout expired with nothing bootable; "
            "volumes_opened=%d fat_volumes=%d sfs_handles=%d entries=0; "
            "the menu stays up and waits for a key (R re-walks, S/A/D still work)",
            (UINT32) mDiagMedia.OpenedCount,
            (UINT32) mDiagMedia.Volumes,
            (UINT32) mDiagMedia.SfsHandles
            );
          SetMessage ("%a", DiagEmptyStatus ());
        } else {
          LogLine (
            "SSE42HV-BOOTMENU: no bootable media - the timeout expired with no storage volume; "
            "the menu stays up and waits for a key (R re-walks, S/A/D still work)"
            );
          SetMessage ("No media found - reboot with the medium inserted (R re-walks only)");
        }
        mCountdown = 0;
        Repaint    = TRUE;
        continue;
      }

      //
      // The timed auto-boot is behind the gate too.  It stops, names the
      // cause, and hands control back to the key loop: the timer can never
      // start a guest under a hypervisor that is not there.  Only [O] then [Y]
      // replaces the refusal, and that is a person's decision, not a timeout.
      //
      if (!HypervisorActive ()) {
        GateLogRefusal ("timeout", mSelected);
        LogLine (
          "SSE42HV-BOOTMENU: GATE: the timer will not boot a guest natively; "
          "the menu stays up (R re-walks, D shows the facts, O then Y overrides)"
          );
        mGateOverrideArmed = FALSE;
        mCountdown         = 0;
        Repaint            = TRUE;
        continue;
      }

      //
      // The timeout boot is the configured default (entry 1 when there is
      // none), skipping any chain that was found bypassed.  It never booted a
      // bypassed entry silently - that is the whole point of the verdict.
      //
      Auto = AutoBootEntry ();
      if (Auto == MENU_MAX_ENTRIES) {
        LogLine (
          "SSE42HV-BOOTMENU: timeout - every entry is bypassed; the menu stays up, "
          "press Enter to boot one anyway"
          );
        mCountdown = 0;
        Repaint    = TRUE;
        continue;
      }

      if (Auto != mSelected) {
        LogLine (
          "SSE42HV-BOOTMENU: timeout - entry %d is bypassed, booting entry %d instead",
          (UINT32)(mSelected + 1),
          (UINT32)(Auto + 1)
          );
        mSelected = Auto;
      }

      LogLine (
        "SSE42HV-BOOTMENU: timeout - booting entry %d%a",
        (UINT32)(Auto + 1),
        (mConfigDefaultIndex == (Auto + 1)) ? " (the configured default)" : ""
        );
      BootSelected (&mEntries[Auto]);
      EnumerateEntries ();
      ScanForBypass ();
      mCountdown = 0;
      Repaint    = TRUE;
      continue;
    }

    //
    // ANY key restarts the countdown - cursor movement included.  That is the
    // contract the board's operator asked for: the timer is a boot deadline,
    // not a one-shot that survives input.  The status row is repainted at once
    // so the reset is visible, not just logged.
    //
    MenuArmCountdown ();
    if (mEntryCount != 0) {
      LogLine (
        "SSE42HV-BOOTMENU: timer reset to %d s at %dms by key scan=0x%x char=0x%x",
        (UINT32) mCountdown,
        (UINT32) MenuClockMs (),
        (UINT32) Key.ScanCode,
        (UINT32) Key.UnicodeChar
        );
      PaintStatusRow ();
    }

    //
    // An armed override never survives another command: moving the selection,
    // opening a screen or a rescan all cancel it, so the only way to boot
    // natively is O followed immediately by Y.
    //
    if (mGateOverrideArmed &&
        (Key.UnicodeChar != L'y') && (Key.UnicodeChar != L'Y') &&
        (Key.UnicodeChar != L'o') && (Key.UnicodeChar != L'O'))
    {
      mGateOverrideArmed = FALSE;
      LogLine ("SSE42HV-BOOTMENU: GATE: override cancelled by another key");
      Repaint = TRUE;
    }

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
      MenuArmCountdown ();
      Repaint    = TRUE;
      continue;
    }

    if ((Key.UnicodeChar == L'a') || (Key.UnicodeChar == L'A')) {
      LogLine ("SSE42HV-BOOTMENU: install screen requested");
      ShowInstall ();
      LogLine ("SSE42HV-BOOTMENU: install screen closed");
      MenuArmCountdown ();
      Repaint    = TRUE;
      continue;
    }

    if ((Key.UnicodeChar == L'c') || (Key.UnicodeChar == L'C')) {
      LogLine ("SSE42HV-BOOTMENU: settings requested");
      ShowSettings ();
      LogLine (
        "SSE42HV-BOOTMENU: settings closed timeout=%d default=%s",
        (UINT32)mConfigTimeout,
        mConfigDefaultText
        );
      ConfigResolveDefault ();
      ScanForBypass ();
      MenuArmCountdown ();
      Repaint    = TRUE;
      continue;
    }

    if ((Key.UnicodeChar == L'v') || (Key.UnicodeChar == L'V')) {
      LogLine ("SSE42HV-BOOTMENU: vtx-enable requested");
      ShowVtxEnable ();
      MenuArmCountdown ();
      Repaint    = TRUE;
      continue;
    }

    if ((Key.UnicodeChar == L'd') || (Key.UnicodeChar == L'D')) {
      LogLine ("SSE42HV-BOOTMENU: diagnostics requested");
      ShowDiagnostics ();
      LogLine ("SSE42HV-BOOTMENU: diagnostics closed");
      MenuArmCountdown ();
      Repaint    = TRUE;
      continue;
    }

    //
    // [U] opens the one-way door: claim the USB controllers for the native
    // stack.  Separate from [R] on purpose - [R] only re-walks what the BIOS
    // already exposes, [U] changes who owns the hardware (and stops INT13 USB).
    //
    if ((Key.UnicodeChar == L'u') || (Key.UnicodeChar == L'U')) {
      LogLine ("SSE42HV-BOOTMENU: USB native requested ([U] on the boot menu)");
      if (ConfirmUsbNative ()) {
        UsbNativeClaimAndRescan ();
      }

      MenuArmCountdown ();
      Repaint    = TRUE;
      continue;
    }

    if ((Key.ScanCode == SCAN_ESC) || (Key.UnicodeChar == L'r') || (Key.UnicodeChar == L'R')) {
      LogLine ("SSE42HV-BOOTMENU: rescan requested");
      DeepRescan ();
      LogLine ("SSE42HV-BOOTMENU: entries=%d after rescan", (UINT32)mEntryCount);
      //
      // A rescan can turn an empty list into a populated one.  The countdown
      // was disarmed then, so arm it here - exactly when there is something to
      // select - and never before.
      //
      MenuArmCountdown ();
      LogLine (
        "SSE42HV-BOOTMENU: countdown %a after rescan entries=%d timeout=%d",
        (mCountdown != 0) ? "armed" : "still disarmed (nothing to boot)",
        (UINT32)mEntryCount,
        (UINT32)mConfigTimeout
        );
      Repaint = TRUE;
      continue;
    }

    //
    // [O] arms the only way past the gate.  It is a separate key from Enter on
    // purpose: Enter is the ordinary boot key and must not be able to start a
    // natively booted guest by itself.
    //
    if ((Key.UnicodeChar == L'o') || (Key.UnicodeChar == L'O')) {
      if (HypervisorActive ()) {
        LogLine ("SSE42HV-BOOTMENU: GATE: override ignored - the hypervisor is active");
        continue;
      }

      if (mEntryCount == 0) {
        LogLine ("SSE42HV-BOOTMENU: GATE: override ignored - there is no entry to boot");
        continue;
      }

      mGateOverrideArmed = TRUE;
      mCountdown         = 0;
      LogLine (
        "SSE42HV-BOOTMENU: GATE OVERRIDE ARMED: entry %d - HYPERVISOR REFUSED: %a; "
        "[Y] boots it NATIVELY, without SSE4.2/POPCNT/XSAVE emulation and without "
        "the hypervisor; any other key cancels",
        (UINT32)(mSelected + 1),
        GateRefusalCause ()
        );
      Repaint = TRUE;
      continue;
    }

    //
    // [Y] confirms the armed override.  This is the deliberate step the gate
    // requires; it states the cost in the log before the loader is started, so
    // a later failure cannot be blamed on the hypervisor.
    //
    if ((Key.UnicodeChar == L'y') || (Key.UnicodeChar == L'Y')) {
      if (!mGateOverrideArmed) {
        LogLine ("SSE42HV-BOOTMENU: GATE: [Y] ignored - no override is armed");
        continue;
      }

      if (HypervisorActive () || (mEntryCount == 0)) {
        mGateOverrideArmed = FALSE;
        LogLine ("SSE42HV-BOOTMENU: GATE: [Y] ignored - the hypervisor is active or no entry exists");
        continue;
      }

      mGateOverrideArmed = FALSE;
      mCountdown         = 0;
      LogLine (
        "SSE42HV-BOOTMENU: GATE OVERRIDE: booting entry %d NATIVELY - the guest "
        "runs WITHOUT the hypervisor and WITHOUT SSE4.2/POPCNT/XSAVE emulation; "
        "this boot is not virtualized",
        (UINT32)(mSelected + 1)
        );
      BootSelected (&mEntries[mSelected]);
      EnumerateEntries ();
      ScanForBypass ();
      mCountdown = 0;
      Repaint    = TRUE;
      continue;
    }

    if (Key.UnicodeChar == CHAR_CARRIAGE_RETURN) {
      if (mEntryCount == 0) {
        LogLine ("SSE42HV-BOOTMENU: Enter with no entries - ignored");
        continue;
      }

      //
      // A hard refusal: Enter is the ordinary boot key, and it must never start
      // a guest while the hypervisor is not active.  The status row says the
      // same thing and [D] carries the reason; [O] then [Y] is the override.
      //
      if (!HypervisorActive ()) {
        GateLogRefusal ("refused", mSelected);
        mGateOverrideArmed = FALSE;
        mCountdown         = 0;
        Repaint            = TRUE;
        continue;
      }

      if (mEntryBypassed[mSelected]) {
        LogLine (
          "SSE42HV-BOOTMENU: user chose entry %d despite HYPERVISOR BYPASSED - booting it",
          (UINT32)(mSelected + 1)
          );
      }

      LogLine ("SSE42HV-BOOTMENU: user selected entry %d", (UINT32)(mSelected + 1));
      BootSelected (&mEntries[mSelected]);
      EnumerateEntries ();
      ScanForBypass ();
      mCountdown = 0;
      Repaint    = TRUE;
    }
  }
}

// ===========================================================================
// The enable-virtualization flow
// ===========================================================================
//
// Branch A (software can enable it) belongs to the driver's CPU gate, which
// writes IA32_FEATURE_CONTROL / clears VM_CR.SVMDIS before VMXON/VMRUN.  What
// is left for the menu is the one state software cannot fix: the firmware
// LOCKED the feature off.  Then the only path is the board's NVRAM setup bit,
// and this flow derives that bit from the ROM, proves the checksum on this
// machine, explains, asks, writes one bit plus the covered checksum bytes,
// cold-resets, and reports on the next boot.
//
// Everything here is read-only until the user's [Y]: the decision runs at
// boot (so the offer / the "no BIOS change needed" / the refusal can be shown)
// but VtxEnableApplyPlan() - the only writer - is reached solely from the
// confirmation screen or the test-only autotest build.
//
// The pure decision/plan/text code is hw/release/bootmenu/Sse42HvVtxEnable.c,
// compiled unchanged by tools/bios/test_vtx_enable.py.  This section is the
// UEFI adapter: CPU facts, CMOS ports, the ROM read ladder, the dump file, the
// reset, and the screen.


STATIC
UINT8
VtxCmosReadByte (
  IN VOID   *Context,
  IN UINT8   Index
  )
{
  (VOID)Context;
  if (Index < 0x80) {
    //
    // Keep NMI disabled for the access; the NMI bit is not part of the data.
    //
    IoWrite8 (0x70, (UINT8)(Index | 0x80));
    return IoRead8 (0x71);
  }

  IoWrite8 (0x72, (UINT8)(Index - 0x80));
  return IoRead8 (0x73);
}

STATIC
BOOLEAN
VtxCmosWriteByte (
  IN VOID   *Context,
  IN UINT8   Index,
  IN UINT8   Value
  )
{
  (VOID)Context;

#if defined(SSE42HV_BOOTMENU_VTX_AUTOTEST)
  if (mVtxCmosDropWriteIndex == Index) {
    //
    // Test-only: the write is silently dropped.  The read-back below then
    // returns the old byte and VtxEnableApplyPlan() fails, which is what the
    // restore-on-failure arm needs.  One shot: the restore must succeed.
    //
    mVtxCmosDropWriteIndex = 0xFF;
    return TRUE;
  }
#endif

  if (Index < 0x80) {
    IoWrite8 (0x70, (UINT8)(Index | 0x80));
    IoWrite8 (0x71, Value);
  } else {
    IoWrite8 (0x72, (UINT8)(Index - 0x80));
    IoWrite8 (0x73, Value);
  }

  return (BOOLEAN)(VtxCmosReadByte (NULL, Index) == Value);
}

STATIC
BOOLEAN
VtxCmosReadAll (
  IN  VOID   *Context,
  OUT UINT8  *Cmos,
  IN  UINTN   Size
  )
{
  UINTN  Index;

  (VOID)Context;
  if (Size < VTX_ENABLE_CMOS_BYTES) {
    return FALSE;
  }
  for (Index = 0; Index < VTX_ENABLE_CMOS_BYTES; Index++) {
    Cmos[Index] = VtxCmosReadByte (NULL, (UINT8)Index);
  }
  return TRUE;
}

STATIC VTX_ENABLE_CMOS_IO  mVtxCmosIo = {
  NULL, VtxCmosReadAll, VtxCmosReadByte, VtxCmosWriteByte
};

//
// The VtxReadRom platform, over IoLib only: PCI config through 0xCF8/0xCFC,
// MMIO through the identity-mapped physical window, and byte I/O for the
// backends whose register file is I/O-mapped.  Read-only in effect: the only
// writes are the SPI controller's own cycle registers, inside the reader.
//
STATIC
UINT32
VtxPciAddress (
  IN UINT8  Bus,
  IN UINT8  Device,
  IN UINT8  Function,
  IN UINT8  Register
  )
{
  return (UINT32)(0x80000000u |
                  ((UINT32)Bus << 16) |
                  ((UINT32)(Device & 0x1Fu) << 11) |
                  ((UINT32)(Function & 7u) << 8) |
                  (Register & 0xFCu));
}

STATIC
UINT8
VtxPciRead8 (
  IN UINT8  Bus,
  IN UINT8  Device,
  IN UINT8  Function,
  IN UINT8  Register
  )
{
  IoWrite32 (0xCF8, VtxPciAddress (Bus, Device, Function, Register));
  return IoRead8 ((UINT16)(0xCFC + (Register & 3u)));
}

STATIC
UINT32
VtxPciRead32 (
  IN UINT8  Bus,
  IN UINT8  Device,
  IN UINT8  Function,
  IN UINT8  Register
  )
{
  IoWrite32 (0xCF8, VtxPciAddress (Bus, Device, Function, Register));
  return IoRead32 (0xCFC);
}

STATIC UINT16
VtxMemRead16 (
  IN UINT32  Address
  )
{
  return MmioRead16 ((UINTN)Address);
}

STATIC UINT32
VtxMemRead32 (
  IN UINT32  Address
  )
{
  return MmioRead32 ((UINTN)Address);
}

STATIC
VOID
VtxMemWrite16 (
  IN UINT32  Address,
  IN UINT16  Value
  )
{
  MmioWrite16 ((UINTN)Address, Value);
}

STATIC
VOID
VtxMemWrite32 (
  IN UINT32  Address,
  IN UINT32  Value
  )
{
  MmioWrite32 ((UINTN)Address, Value);
}

STATIC
VOID
VtxIoWrite8 (
  IN UINT16  Port,
  IN UINT8   Value
  )
{
  IoWrite8 (Port, Value);
}

STATIC
UINT8
VtxIoRead8 (
  IN UINT16  Port
  )
{
  return IoRead8 (Port);
}

STATIC
UINT8
VtxMemRead8 (
  IN UINT32  Address
  )
{
  return MmioRead8 ((UINTN)Address);
}

STATIC
VOID
VtxMemWrite8 (
  IN UINT32  Address,
  IN UINT8   Value
  )
{
  MmioWrite8 ((UINTN)Address, Value);
}

STATIC VTX_ROM_READ_IO  mVtxRomIo = {
  VtxPciRead8, VtxPciRead32,
  VtxMemRead16, VtxMemRead32,
  VtxMemWrite16, VtxMemWrite32,
  VtxIoWrite8, VtxIoRead8,
  VtxMemRead8, VtxMemWrite8
};

/**
  Read the CPU facts the decision needs.  Every MSR read is gated on the CPUID
  bit that says the MSR exists, so a CPU without the feature cannot fault the
  menu.
**/
STATIC
VOID
VtxReadCpuFacts (
  OUT VTX_ENABLE_CPU  *Cpu
  )
{
  UINT32  Eax;
  UINT32  Ebx;
  UINT32  Ecx;
  UINT32  Edx;
  UINT32  MaxLeaf;
  UINT32  VendorEbx;
  UINT32  VendorEcx;
  UINT32  VendorEdx;
  BOOLEAN IsIntel;
  BOOLEAN IsAmd;

  ZeroMem (Cpu, sizeof (*Cpu));
  Cpu->HypervisorActive = HypervisorActive ();
  Cpu->CpuName          = "unknown CPU";

  //
  // CPUID.0 returns the vendor in EBX:EDX:ECX.  It must be captured here:
  // CPUID.1 overwrites those registers with the brand/feature words, and
  // reading the vendor after that call is how the first version of this
  // function classified every Intel part as AMD (measured in the Bochs arm).
  //
  AsmCpuid (0, &MaxLeaf, &VendorEbx, &VendorEcx, &VendorEdx);
  IsIntel = (BOOLEAN)((VendorEbx == 0x756E6547u) &&
                      (VendorEdx == 0x49656E69u) &&
                      (VendorEcx == 0x6C65746Eu));
  IsAmd   = (BOOLEAN)((VendorEbx == 0x68747541u) &&
                      (VendorEdx == 0x69746E65u) &&
                      (VendorEcx == 0x444D4163u));

  if ((MaxLeaf < 1) || (!IsIntel && !IsAmd)) {
    Cpu->Vendor = VtxCpuVendorOther;
    return;
  }

  AsmCpuid (1, &Eax, &Ebx, &Ecx, &Edx);

  if (IsIntel) {
    Cpu->Vendor        = VtxCpuVendorIntel;
    Cpu->CpuName       = "Intel";
    Cpu->CpuHasFeature = (BOOLEAN)((Ecx & BIT5) != 0);
    if (Cpu->CpuHasFeature) {
      Cpu->FeatureControl = AsmReadMsr64 (0x3A);
    }
    return;
  }

  Cpu->Vendor  = VtxCpuVendorAmd;
  Cpu->CpuName = "AMD";
  AsmCpuid (0x80000000u, &Eax, &Ebx, &Ecx, &Edx);
  MaxLeaf = Eax;
  if (MaxLeaf >= 0x80000001u) {
    AsmCpuid (0x80000001u, &Eax, &Ebx, &Ecx, &Edx);
    Cpu->CpuHasFeature = (BOOLEAN)((Ecx & BIT2) != 0);
  }
  if (Cpu->CpuHasFeature) {
    Cpu->VmCr = AsmReadMsr64 (0xC0010114);
    Cpu->Efer = AsmReadMsr64 (0xC0000080);
  }
}

STATIC
VOID
VtxBuildText (
  VOID
  )
{
  VtxEnableDescribe (
    &mVtxResult,
    mVtxHeadline,
    sizeof (mVtxHeadline),
    mVtxExplain,
    sizeof (mVtxExplain)
    );
}

/**
  Decide once per boot.  Read-only: the ROM is read and the analysis run, but
  no CMOS byte, no flash byte and no file is written here.
**/
STATIC
VOID
VtxPrepare (
  VOID
  )
{
  CONST CHAR8  *RomReason;
  UINTN         RomSize;
  BOOLEAN       CmosValid;

  if (mVtxPrepared) {
    return;
  }
  mVtxPrepared = TRUE;

  VtxReadCpuFacts (&mVtxCpu);

  CmosValid = VtxCmosReadAll (NULL, mVtxCmos, sizeof (mVtxCmos));
  RomReason = NULL;
  RomSize   = 0;

  ZeroMem (&mVtxAnalysis, sizeof (mVtxAnalysis));
  ZeroMem (&mVtxRead, sizeof (mVtxRead));

  //
  // Only the locked state needs the ROM.  Reading it for every boot would
  // delay the menu (and touch the flash) for a machine that has nothing to
  // derive.
  //
  if (!mVtxCpu.HypervisorActive && mVtxCpu.CpuHasFeature) {
    BOOLEAN  Locked;

    Locked = FALSE;
    if (mVtxCpu.Vendor == VtxCpuVendorIntel) {
      Locked = (BOOLEAN)(((mVtxCpu.FeatureControl & BIT0) != 0) &&
                         ((mVtxCpu.FeatureControl & BIT2) == 0));
    } else if (mVtxCpu.Vendor == VtxCpuVendorAmd) {
      Locked = (BOOLEAN)(((mVtxCpu.VmCr & 0x10u) != 0) &&
                         ((mVtxCpu.VmCr & 0x08u) != 0));
    }

    if (Locked) {
      mVtxRom    = AllocatePool (VTX_ROM_MAX);
      mVtxDecode = AllocatePool (VTX_DECODE_MAX);
      if ((mVtxRom == NULL) || (mVtxDecode == NULL)) {
        RomReason = "the ROM/decode buffers could not be allocated";
      } else {
        if (!VtxReadRom (&mVtxRomIo, mVtxRom, VTX_ROM_MAX, &mVtxRead)) {
          RomReason = mVtxRead.Reason;
        } else {
          RomSize = mVtxRead.RomSize;
          ZeroMem (&mVtxWork, sizeof (mVtxWork));
          mVtxWork.DecodeBuffer = mVtxDecode;
          mVtxWork.DecodeSize   = VTX_DECODE_MAX;
          (VOID)VtxRomAnalyse (
                  mVtxRom, RomSize, NULL, 0,
                  &mVtxWork, &mVtxAnalysis
                  );
        }
      }

      if (mVtxRom != NULL) {
        FreePool (mVtxRom);
        mVtxRom = NULL;
      }
      if (mVtxDecode != NULL) {
        FreePool (mVtxDecode);
        mVtxDecode = NULL;
      }
    }
  }

  (VOID)VtxEnableDecide (
          &mVtxCpu,
          (RomSize != 0) ? &mVtxAnalysis : NULL,
          RomReason,
          mVtxCmos,
          CmosValid,
          &mVtxResult
          );
  VtxBuildText ();

  LogLine (
    "SSE42HV-BOOTMENU: vtx-enable decision=%a code=%a cpu=%a feature=%d "
    "hypervisor=%d",
    VtxEnableDecisionName (mVtxResult.Decision),
    mVtxResult.ReasonCode,
    mVtxCpu.CpuName,
    mVtxCpu.CpuHasFeature ? 1 : 0,
    mVtxCpu.HypervisorActive ? 1 : 0
    );
  if (RomSize != 0) {
    LogLine (
      "SSE42HV-BOOTMENU: vtx-enable rom=%lu bytes rung=%u target=%u core=%a "
      "cmos=0x%02x bit=%u mask=0x%02x sum=0x%04x verified=%d",
      (UINT64)RomSize,
      (UINT32)mVtxRead.Rung,
      (UINT32)mVtxAnalysis.Target,
      (mVtxResult.CoreName != NULL) ? mVtxResult.CoreName : "unknown",
      (UINT32)mVtxResult.CmosLogical,
      (UINT32)mVtxResult.CmosBit,
      (UINT32)mVtxResult.CmosMask,
      (UINT32)((mVtxResult.ChecksumCount != 0) ? mVtxResult.Computed[0] : 0),
      mVtxResult.ChecksumVerified ? 1 : 0
      );
  } else if (RomReason != NULL) {
    LogLine ("SSE42HV-BOOTMENU: vtx-enable rom not read: %a", RomReason);
  }
  LogLine ("SSE42HV-BOOTMENU: vtx-enable headline=%a", mVtxHeadline);

  if (mVtxResult.Decision == VtxEnableOffer) {
    LogLine (
      "SSE42HV-BOOTMENU: vtx-enable PLAN byte 0x%02x 0x%02x->0x%02x "
      "sum 0x%04x->0x%04x writes=%u covered=%d (awaiting [V] and [Y])",
      (UINT32)mVtxResult.Plan.Index[0],
      (UINT32)mVtxResult.Plan.Old[0],
      (UINT32)mVtxResult.Plan.New[0],
      (UINT32)mVtxResult.OldChecksum,
      (UINT32)mVtxResult.NewChecksum,
      (UINT32)mVtxResult.Plan.Count,
      mVtxResult.CoversTarget ? 1 : 0
      );
  }
}

STATIC
BOOLEAN
VtxOfferAvailable (
  VOID
  )
{
  return (BOOLEAN)((mVtxResult.Decision == VtxEnableOffer) && !mVtxSuppressOffer);
}

/**
  Store one file on the medium this menu was loaded from, through the same
  verified path the settings screen uses.
**/
STATIC
EFI_STATUS
VtxStoreFile (
  IN CONST CHAR16  *Path,
  IN CONST VOID    *Data,
  IN UINTN          Length
  )
{
  EFI_HANDLE                       Volume;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *SimpleFs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_STATUS                       Status;

  Volume   = (mSelfImage != NULL) ? mSelfImage->DeviceHandle : NULL;
  SimpleFs = NULL;
  Root     = NULL;
  if (Volume == NULL) {
    return EFI_NOT_FOUND;
  }
  if (EFI_ERROR (gBS->HandleProtocol (Volume, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&SimpleFs)) ||
      (SimpleFs == NULL) ||
      EFI_ERROR (SimpleFs->OpenVolume (SimpleFs, &Root)) ||
      (Root == NULL))
  {
    return EFI_NOT_FOUND;
  }

  Status = ConfigEnsureDir (Root);
  if (!EFI_ERROR (Status)) {
    Status = ConfigWriteVerified (Root, Path, (CONST CHAR8 *)Data, Length);
  }
  Root->Close (Root);
  return Status;
}

/**
  Write the recovery artefact: the whole 256-byte CMOS image, plus a text
  sidecar naming the CPU, the derived target, the verified checksum and the
  plan.  This happens before the first write, always.
**/
STATIC
BOOLEAN
VtxDumpCmos (
  IN CONST UINT8  *Cmos
  )
{
  EFI_TIME  Time;
  CHAR8     Text[640];
  UINTN     Used;
  UINTN     Length;

  ZeroMem (&Time, sizeof (Time));
  (VOID)gRT->GetTime (&Time, NULL);
  AsciiSPrint (
    mVtxDumpName, sizeof (mVtxDumpName),
    "CMOS_%04d%02d%02d_%02d%02d%02d.BIN",
    (UINT32)Time.Year, (UINT32)Time.Month, (UINT32)Time.Day,
    (UINT32)Time.Hour, (UINT32)Time.Minute, (UINT32)Time.Second
    );
  UnicodeSPrint (mVtxDumpPath, sizeof (mVtxDumpPath), L"\\SSE42HV\\%a", mVtxDumpName);

  if (EFI_ERROR (VtxStoreFile (mVtxDumpPath, Cmos, VTX_ENABLE_CMOS_BYTES))) {
    LogLine ("SSE42HV-BOOTMENU: vtx-enable dump FAILED for %s - refusing to write", mVtxDumpPath);
    return FALSE;
  }
  LogLine (
    "SSE42HV-BOOTMENU: vtx-enable dump %s (%u bytes, the recovery image)",
    mVtxDumpPath, (UINT32)VTX_ENABLE_CMOS_BYTES
    );

  Used = AsciiSPrint (
           Text, sizeof (Text),
           "# Sse42Hv virtualization NVRAM attempt\r\n"
           "# The BIN next to this file is the whole CMOS before the write.\r\n"
           "cpu=%a feature=%d\r\n"
           "decision=%a\r\n"
           "target=CMOS 0x%02x bit %u mask 0x%02x bank=%u\r\n"
           "old=0x%02x new=0x%02x\r\n"
           "sum_old=0x%04x sum_new=0x%04x covered=%d\r\n"
           "core=%a bios=%a\r\n",
           mVtxCpu.CpuName, mVtxCpu.CpuHasFeature ? 1 : 0,
           VtxEnableDecisionName (mVtxResult.Decision),
           (UINT32)mVtxResult.CmosLogical, (UINT32)mVtxResult.CmosBit,
           (UINT32)mVtxResult.CmosMask, (UINT32)mVtxResult.Bank,
           (UINT32)mVtxResult.OldValue, (UINT32)mVtxResult.NewValue,
           (UINT32)mVtxResult.OldChecksum, (UINT32)mVtxResult.NewChecksum,
           mVtxResult.CoversTarget ? 1 : 0,
           (mVtxResult.CoreName != NULL) ? mVtxResult.CoreName : "unknown",
           (mVtxResult.BiosVersion != NULL) ? mVtxResult.BiosVersion : "unknown"
           );
  Length = Used;
  if ((Length > 0) && (Length < sizeof (Text) - 5)) {
    CHAR16        *Dot;
    CHAR16        TxtPath[64];
    UINTN         Base;

    CopyMem (TxtPath, mVtxDumpPath, sizeof (TxtPath));
    Dot = NULL;
    for (Base = 0; TxtPath[Base] != 0; Base++) {
      if (TxtPath[Base] == L'.') {
        Dot = &TxtPath[Base];
      }
    }
    if (Dot != NULL) {
      UnicodeSPrint (Dot, 8 * sizeof (CHAR16), L".TXT");
      if (EFI_ERROR (VtxStoreFile (TxtPath, Text, Length))) {
        LogLine ("SSE42HV-BOOTMENU: vtx-enable sidecar write failed (the BIN is the artifact)");
      }
    }
  }
  return TRUE;
}

/**
  Write the attempt marker that the next boot reads to report the outcome.
  Best-effort: a failure does not block the write the user confirmed, but it
  is logged (the BIN dump remains the recovery artefact).
**/
STATIC
VOID
VtxWriteAttempt (
  IN CONST UINT8  *Cmos
  )
{
  CHAR8  Text[512];
  UINTN  Length;

  (VOID)Cmos;
  Length = AsciiSPrint (
             Text, sizeof (Text),
             "attempt=1\r\n"
             "dump=%a\r\n"
             "target=0x%02x bit=%u mask=0x%02x\r\n"
             "old=0x%02x new=0x%02x\r\n"
             "sum=0x%04x\r\n"
             "cold-reset=1\r\n",
             mVtxDumpName,
             (UINT32)mVtxResult.CmosLogical, (UINT32)mVtxResult.CmosBit,
             (UINT32)mVtxResult.CmosMask,
             (UINT32)mVtxResult.OldValue, (UINT32)mVtxResult.NewValue,
             (UINT32)mVtxResult.NewChecksum
             );
  if (EFI_ERROR (VtxStoreFile (VTX_ATTEMPT_PATH, Text, Length))) {
    LogLine ("SSE42HV-BOOTMENU: vtx-enable attempt marker write failed (the dump still identifies the change)");
  } else {
    LogLine ("SSE42HV-BOOTMENU: vtx-enable attempt marker written to %s", VTX_ATTEMPT_PATH);
  }
}

/**
  Read the attempt marker (if any) and state what this boot observed.  This is
  the after-reboot report: the MSR is read again by VtxPrepare(), so the
  sentence is about the real state, not a promise.
**/
STATIC
VOID
VtxBootReport (
  VOID
  )
{
  EFI_HANDLE                       Volume;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *SimpleFs;
  EFI_FILE_PROTOCOL                *Root;
  CHAR8                            Text[256];
  UINTN                            Length;

  Volume   = (mSelfImage != NULL) ? mSelfImage->DeviceHandle : NULL;
  SimpleFs = NULL;
  Root     = NULL;
  Length   = 0;

  if (Volume != NULL) {
    if (!EFI_ERROR (gBS->HandleProtocol (Volume, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&SimpleFs)) &&
        (SimpleFs != NULL) &&
        !EFI_ERROR (SimpleFs->OpenVolume (SimpleFs, &Root)) &&
        (Root != NULL))
    {
      Length = ConfigReadFile (Root, VTX_ATTEMPT_PATH, Text, sizeof (Text));
      Root->Close (Root);
    }
  }

  if (Length == 0) {
    return;
  }

  mVtxSuppressOffer = TRUE;
  if (HypervisorActive ()) {
    AsciiSPrint (mVtxReport, sizeof (mVtxReport),
                 "virtualization: the NVRAM change took effect - hypervisor ACTIVE");
  } else if (mVtxResult.Decision == VtxEnableAlreadyAttempted) {
    AsciiSPrint (mVtxReport, sizeof (mVtxReport),
                 "virtualization: the firmware reverted the change - this NVRAM does not accept it this way");
  } else if (mVtxResult.Decision == VtxEnableOffer) {
    AsciiSPrint (mVtxReport, sizeof (mVtxReport),
                 "virtualization: the firmware cleared the bit and reloaded its defaults");
  } else if (mVtxResult.Decision == VtxEnableAlreadyEnabled) {
    AsciiSPrint (mVtxReport, sizeof (mVtxReport),
                 "virtualization: the CPU setting took effect, but the hypervisor failed later - [D]");
  } else {
    AsciiSPrint (mVtxReport, sizeof (mVtxReport),
                 "virtualization: written and checksummed; this boot reports %a - [D]",
                 VtxEnableDecisionName (mVtxResult.Decision));
  }
  LogLine ("SSE42HV-BOOTMENU: vtx-enable report: %a", mVtxReport);
  LogLine ("SSE42HV-BOOTMENU: vtx-enable report state=%a attempt-bytes=%u",
           VtxEnableDecisionName (mVtxResult.Decision), (UINT32)Length);
}

#if defined(SSE42HV_BOOTMENU_VTX_AUTOTEST)
STATIC
VOID
VtxAutotestLogCmos (
  IN CONST CHAR8  *When,
  IN CONST UINT8  *Cmos
  )
{
  STATIC CONST CHAR8  Hex[] = "0123456789abcdef";
  UINTN               Row;
  UINTN               Col;
  CHAR8               Line[33];

  if (Cmos == NULL) {
    LogLine ("SSE42HV-BOOTMENU: vtx-autotest cmos %a <null>", When);
    return;
  }
  for (Row = 0; Row < VTX_ENABLE_CMOS_BYTES / 16; Row++) {
    for (Col = 0; Col < 16; Col++) {
      UINT8  Byte;

      Byte = Cmos[Row * 16 + Col];
      Line[Col * 2]     = Hex[(Byte >> 4) & 0xFu];
      Line[Col * 2 + 1] = Hex[Byte & 0xFu];
    }
    Line[32] = 0;
    LogLine (
      "SSE42HV-BOOTMENU: vtx-autotest cmos %a row=%02u %a",
      When, (UINT32)Row, Line
      );
  }
}

STATIC
VOID
VtxAutotestLogCmosNow (
  IN CONST CHAR8  *When
  )
{
  UINT8  Image[VTX_ENABLE_CMOS_BYTES];

  if (VtxCmosReadAll (NULL, Image, sizeof (Image))) {
    VtxAutotestLogCmos (When, Image);
  } else {
    LogLine ("SSE42HV-BOOTMENU: vtx-autotest cmos %a read FAILED", When);
  }
}
#endif

/**
  Confirm and write.  This is the only path to a CMOS write besides the
  test-only autotest, and it re-reads and re-decides before touching anything:
  the dump, the checksum verify and the plan are all recomputed on the fresh
  image, so a value that changed since the dry run is a refusal, not a write.
**/
STATIC
BOOLEAN
VtxConfirmAndWrite (
  VOID
  )
{
  UINT8              Fresh[VTX_ENABLE_CMOS_BYTES];
  UINT8              ReadBack[VTX_ENABLE_CMOS_BYTES];
  VTX_ENABLE_RESULT  Again;
  UINTN              Index;

  if (!VtxCmosReadAll (NULL, Fresh, sizeof (Fresh))) {
    LogLine ("SSE42HV-BOOTMENU: vtx-enable: the fresh CMOS read failed - refusing");
    SetMessage ("CMOS read failed - nothing was written");
    return FALSE;
  }
#if defined(SSE42HV_BOOTMENU_VTX_AUTOTEST)
  VtxAutotestLogCmos ("confirm-before", Fresh);
#endif
  (VOID)VtxEnableDecide (&mVtxCpu, &mVtxAnalysis, NULL, Fresh, TRUE, &Again);
  if (Again.Decision != VtxEnableOffer) {
    LogLine ("SSE42HV-BOOTMENU: vtx-enable: the fresh decision is %a - refusing",
             VtxEnableDecisionName (Again.Decision));
    SetMessage ("NVRAM state changed - the write is no longer offered (%a)",
                VtxEnableDecisionName (Again.Decision));
    return FALSE;
  }

  //
  // TOCTOU: the re-decided plan must be the dry run's plan, byte for byte.
  // Comparing Again.Plan.Old[] against Fresh[] (the older version of this
  // check) compared the fresh image with the plan derived from that same fresh
  // image, which is always true; it could never catch a byte that changed
  // between the boot-time decision and the user's [Y].  Comparing the two
  // plans is the real guard: it covers the data byte and both checksum bytes,
  // so a changed target, a changed checksum, or a checksum that is still valid
  // but not the one explained on the screen, is a refusal.
  //
  if (Again.Plan.Count != mVtxResult.Plan.Count) {
    LogLine (
      "SSE42HV-BOOTMENU: vtx-enable: the plan changed since the dry run "
      "(writes %u -> %u) - refusing",
      (UINT32)mVtxResult.Plan.Count, (UINT32)Again.Plan.Count
      );
    SetMessage ("NVRAM state changed since the dry run - nothing was written");
    return FALSE;
  }
  for (Index = 0; Index < Again.Plan.Count; Index++) {
    if ((Again.Plan.Index[Index] != mVtxResult.Plan.Index[Index]) ||
        (Again.Plan.Old[Index]   != mVtxResult.Plan.Old[Index]) ||
        (Again.Plan.New[Index]   != mVtxResult.Plan.New[Index]))
    {
      LogLine (
        "SSE42HV-BOOTMENU: vtx-enable: plan byte %u changed since the dry run "
        "(now 0x%02x 0x%02x->0x%02x, dry run 0x%02x 0x%02x->0x%02x) - refusing",
        (UINT32)Index,
        (UINT32)Again.Plan.Index[Index],
        (UINT32)Again.Plan.Old[Index], (UINT32)Again.Plan.New[Index],
        (UINT32)mVtxResult.Plan.Index[Index],
        (UINT32)mVtxResult.Plan.Old[Index], (UINT32)mVtxResult.Plan.New[Index]
        );
      SetMessage ("NVRAM byte 0x%02x changed since the dry run - nothing was written",
                  (UINT32)mVtxResult.Plan.Index[Index]);
      return FALSE;
    }
  }

  //
  // The dump is the recovery artefact and must exist before the first write.
  //
  if (!VtxDumpCmos (Fresh)) {
    SetMessage ("Could not write the CMOS dump - nothing was written");
    return FALSE;
  }

  LogLine (
    "SSE42HV-BOOTMENU: vtx-enable: WRITE byte 0x%02x 0x%02x->0x%02x, sum 0x%02x/0x%02x -> 0x%04x (checksum verified)",
    (UINT32)Again.Plan.Index[0],
    (UINT32)Again.Plan.Old[0], (UINT32)Again.Plan.New[0],
    (UINT32)Again.Plan.Old[1], (UINT32)Again.Plan.Old[2],
    (UINT32)Again.NewChecksum
    );

  if (!VtxEnableApplyPlan (&mVtxCmosIo, &Again, ReadBack, sizeof (ReadBack))) {
    LogLine ("SSE42HV-BOOTMENU: vtx-enable: READ-BACK VERIFY FAILED - restoring the dumped bytes");
    //
    // Restore the three bytes from the plan's old values.  The dump has the
    // whole image; this restores only what this flow touched, which is the
    // part it can prove.
    //
    for (Index = 0; Index < Again.Plan.Count; Index++) {
      (VOID)VtxCmosWriteByte (NULL, Again.Plan.Index[Index], Again.Plan.Old[Index]);
    }
#if defined(SSE42HV_BOOTMENU_VTX_AUTOTEST)
    VtxAutotestLogCmosNow ("after-restore");
#endif
    SetMessage ("Write verification failed - the original bytes were restored");
    return FALSE;
  }

#if defined(SSE42HV_BOOTMENU_VTX_AUTOTEST)
  VtxAutotestLogCmos ("after-write", ReadBack);
#endif
  LogLine ("SSE42HV-BOOTMENU: vtx-enable: read-back verified; writing the attempt marker and cold-resetting");
  VtxWriteAttempt (ReadBack);
  LogLine ("SSE42HV-BOOTMENU: vtx-enable: COLD RESET now (a warm reset can leave the MSR as it was)");
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
  LogLine ("SSE42HV-BOOTMENU: vtx-enable: ResetSystem returned - the cold reset did not happen");
  SetMessage ("Cold reset was refused by the firmware - power-cycle to apply the change");
  return FALSE;
}

/**
  The confirmation screen: the derived explanation, the dry-run plan, and the
  explicit [Y].  [Esc] or any other key cancels without writing.
**/
STATIC
VOID
ShowVtxEnable (
  VOID
  )
{
  EFI_INPUT_KEY  Key;
  BOOLEAN        Got;
  BOOLEAN        WasGraphical;
  UINTN          Row;
  UINTN          LineStart;
  UINTN          Length;
  CHAR8          Line[MENU_COLS + 1];
  CHAR8          Plan[3][MENU_COLS + 1];

  VtxPrepare ();
  if (!VtxOfferAvailable ()) {
    LogLine ("SSE42HV-BOOTMENU: vtx-enable requested without an offer: %a",
             mVtxResult.ReasonCode);
    SetMessage ("%a", mVtxHeadline);
    return;
  }

  WasGraphical = Sse42HvBootGfxActive ();
  if (WasGraphical) {
    Sse42HvBootGfxEnd ();
    ClearScreenBoth ();
  }

  LogLine ("SSE42HV-BOOTMENU: vtx-enable screen begin decision=%a", mVtxResult.ReasonCode);
  InstallScreenReset ();
  InstallLine (0, INSTALL_STYLE_HEADER, "Sse42Hv ENABLE VIRTUALIZATION - one NVRAM bit, verified");

  Row = 1;
  Length = 0;
  while (mVtxExplain[Length] != 0) {
    Length++;
  }
  LineStart = 0;
  while ((LineStart < Length) && (Row < 20)) {
    UINTN  End;
    UINTN  LastSpace;
    UINTN  Take;

    End = LineStart;
    LastSpace = 0;
    while ((End < Length) && ((End - LineStart) < (MENU_COLS - 2))) {
      if (mVtxExplain[End] == ' ') {
        LastSpace = End;
      }
      End++;
    }
    if (End >= Length) {
      Take = Length - LineStart;
    } else if (LastSpace > LineStart) {
      Take = LastSpace - LineStart;
    } else {
      Take = End - LineStart;
    }
    if (Take > MENU_COLS) {
      Take = MENU_COLS;
    }
    CopyMem (Line, mVtxExplain + LineStart, Take);
    Line[Take] = 0;
    InstallLine (Row, INSTALL_STYLE_NORMAL, "%a", Line);
    Row++;
    LineStart += Take;
    while ((LineStart < Length) && (mVtxExplain[LineStart] == ' ')) {
      LineStart++;
    }
  }

  AsciiSPrint (Plan[0], sizeof (Plan[0]),
               "PLAN: byte 0x%02x 0x%02x -> 0x%02x",
               (UINT32)mVtxResult.Plan.Index[0],
               (UINT32)mVtxResult.Plan.Old[0],
               (UINT32)mVtxResult.Plan.New[0]);
  if (mVtxResult.Plan.Count == 3) {
    AsciiSPrint (Plan[1], sizeof (Plan[1]),
                 "      checksum 0x%02x/0x%02x -> 0x%04x (recomputed over the unmodified image and matched)",
                 (UINT32)mVtxResult.Plan.Index[1],
                 (UINT32)mVtxResult.Plan.Index[2],
                 (UINT32)mVtxResult.NewChecksum);
  } else {
    AsciiSPrint (Plan[1], sizeof (Plan[1]),
                 "      this byte is outside the checksum's coverage - only the bit is written");
  }
  AsciiSPrint (Plan[2], sizeof (Plan[2]),
               "      dump first: %s (the recovery image)", mVtxDumpPath);
  InstallLine (Row++, INSTALL_STYLE_KEY, "%a", Plan[0]);
  InstallLine (Row++, INSTALL_STYLE_NORMAL, "%a", Plan[1]);
  InstallLine (Row++, INSTALL_STYLE_DIM, "%a", Plan[2]);
  InstallLine (ROW_STATUS, INSTALL_STYLE_KEY, "  [Y] write and cold-reboot    [Esc] cancel (nothing is written)");
  InstallLine (ROW_COPYRIGHT, INSTALL_STYLE_DIM,
               "  Best-effort: if the firmware rejects it, it loads defaults and the setting reverts - no data loss.");
  InstallCentered (ROW_SUPPORT, SSE42HV_COPYRIGHT_LINE, INSTALL_STYLE_DIM);
  InstallPaint ();

  for ( ; ; ) {
    do {
      Got = WaitForKey (1000, &Key);
    } while (!Got);

    if ((Key.UnicodeChar == L'y') || (Key.UnicodeChar == L'Y')) {
      LogLine ("SSE42HV-BOOTMENU: vtx-enable CONFIRMED by the user");
      (VOID)VtxConfirmAndWrite ();
      break;
    }

    if ((Key.ScanCode == SCAN_ESC) || (Key.UnicodeChar != 0)) {
      LogLine ("SSE42HV-BOOTMENU: vtx-enable CANCELLED - nothing was written");
      SetMessage ("Virtualization change cancelled - nothing was written");
      break;
    }
  }

  LogLine ("SSE42HV-BOOTMENU: vtx-enable screen end");

  if (WasGraphical) {
    if (!Sse42HvBootGfxBegin ()) {
      ClearScreenBoth ();
    }
  }
}

#if defined(SSE42HV_BOOTMENU_VTX_AUTOTEST)
/**
  Test-only: run the flow with no keyboard, so a Bochs arm can assert the
  decision, the derived text, the checksum verify, the write, the cold reset
  and the next boot's report.

    mode 1: if the decision is OFFER, dump -> verify -> write -> cold reset;
            otherwise log the refusal and halt without writing.
    mode 2: log the decision and text, then decline (no write) and halt.
    mode 3: TOCTOU.  After the boot-time decision, change the target byte and
            recompute the covering checksum so the live image is still valid;
            the confirmation path must re-decide to a different plan and refuse.
    mode 4: restore.  Drop the first checksum write, so the plan's read-back
            fails; the confirmation path must restore the bytes it changed.

  And every mode logs the whole 256-byte CMOS image before/after, so the arm
  can byte-compare the image and prove exactly which bytes changed.

  Never part of a shipped image: the macro is only set by the test build, and
  the release probe asserts the shipped menu has no autotest.
**/
STATIC
VOID
VtxAutotest (
  VOID
  )
{
  VtxPrepare ();
  LogLine ("SSE42HV-BOOTMENU: vtx-autotest begin mode=%d decision=%a code=%a",
           (UINT32)SSE42HV_BOOTMENU_VTX_AUTOTEST,
           VtxEnableDecisionName (mVtxResult.Decision),
           mVtxResult.ReasonCode);
  LogLine ("SSE42HV-BOOTMENU: vtx-autotest headline=%a", mVtxHeadline);
  LogLine ("SSE42HV-BOOTMENU: vtx-autotest explain=%a", mVtxExplain);
  if (mVtxResult.HasTarget) {
    LogLine ("SSE42HV-BOOTMENU: vtx-autotest derived cmos=0x%02x bit=%u mask=0x%02x "
             "sums=%u verified=%d covered=%d plan=%u",
             (UINT32)mVtxResult.CmosLogical, (UINT32)mVtxResult.CmosBit,
             (UINT32)mVtxResult.CmosMask, (UINT32)mVtxResult.ChecksumCount,
             mVtxResult.ChecksumVerified ? 1 : 0,
             mVtxResult.CoversTarget ? 1 : 0,
             (UINT32)mVtxResult.Plan.Count);
  }
  if (mVtxResult.Decision == VtxEnableOffer) {
    LogLine (
      "SSE42HV-BOOTMENU: vtx-autotest plan byte 0x%02x 0x%02x->0x%02x "
      "sum 0x%04x->0x%04x writes=%u covered=%d",
      (UINT32)mVtxResult.Plan.Index[0],
      (UINT32)mVtxResult.Plan.Old[0], (UINT32)mVtxResult.Plan.New[0],
      (UINT32)mVtxResult.OldChecksum, (UINT32)mVtxResult.NewChecksum,
      (UINT32)mVtxResult.Plan.Count, mVtxResult.CoversTarget ? 1 : 0
      );
  }
  VtxAutotestLogCmosNow ("before");

#if SSE42HV_BOOTMENU_VTX_AUTOTEST == 2
  if (VtxOfferAvailable ()) {
    LogLine ("SSE42HV-BOOTMENU: vtx-autotest DECLINED (mode 2) - nothing written");
  } else {
    LogLine ("SSE42HV-BOOTMENU: vtx-autotest not offered (%a) - nothing written",
             mVtxResult.ReasonCode);
  }
  VtxAutotestLogCmosNow ("after-decline");
  if (mVtxReport[0] != 0) {
    LogLine ("SSE42HV-BOOTMENU: vtx-autotest report=%a", mVtxReport);
  }
  LogLine ("SSE42HV-BOOTMENU: vtx-autotest done");
  CpuDeadLoop ();
#elif SSE42HV_BOOTMENU_VTX_AUTOTEST == 3
  //
  // TOCTOU: after the dry run, change the target byte (keeping the bit clear)
  // and recompute the covering checksum, so the live image is still valid but
  // its plan is NOT the plan the user was shown.  The confirmation path's
  // re-decide succeeds with a different plan; the dry-run-plan comparison is
  // the only thing that can refuse it, and it must.
  //
  if (!VtxOfferAvailable ()) {
    LogLine ("SSE42HV-BOOTMENU: vtx-autotest not offered (%a) - nothing written",
             mVtxResult.ReasonCode);
    VtxAutotestLogCmosNow ("after-refusal");
    LogLine ("SSE42HV-BOOTMENU: vtx-autotest done");
    CpuDeadLoop ();
  }
  {
    UINT8   Mutated[VTX_ENABLE_CMOS_BYTES];
    UINT8   NewTarget;
    UINT16  NewSum;
    UINT32  C;

    NewSum   = 0;
    NewTarget = (UINT8)(mVtxResult.Plan.Old[0] ^ 0x01);
    if (!VtxCmosReadAll (NULL, Mutated, sizeof (Mutated))) {
      LogLine ("SSE42HV-BOOTMENU: vtx-autotest TOCTOU CMOS read FAILED");
    } else {
      Mutated[mVtxResult.CmosLogical] = NewTarget;
      for (C = 0; C < mVtxResult.ChecksumCount; C++) {
        if (mVtxResult.Checksums[C].CoversTarget) {
          (VOID)VtxEnableCheckChecksum (
                  Mutated, sizeof (Mutated), &mVtxResult.Checksums[C], &NewSum
                  );
          (VOID)VtxCmosWriteByte (
                  NULL, mVtxResult.Checksums[C].StorageHi, (UINT8)(NewSum >> 8)
                  );
          (VOID)VtxCmosWriteByte (
                  NULL, mVtxResult.Checksums[C].StorageLo, (UINT8)(NewSum & 0xFF)
                  );
          break;
        }
      }
      (VOID)VtxCmosWriteByte (NULL, (UINT8)mVtxResult.CmosLogical, NewTarget);
      LogLine (
        "SSE42HV-BOOTMENU: vtx-autotest TOCTOU mutated byte 0x%02x 0x%02x->0x%02x "
        "and its checksum 0x%04x after the dry run",
        (UINT32)mVtxResult.CmosLogical,
        (UINT32)mVtxResult.Plan.Old[0], (UINT32)NewTarget, (UINT32)NewSum
        );
    }
  }
  VtxAutotestLogCmosNow ("after-mutation");
  (VOID)VtxConfirmAndWrite ();
  VtxAutotestLogCmosNow ("after-toctou");
  LogLine ("SSE42HV-BOOTMENU: vtx-autotest done");
  CpuDeadLoop ();
#elif SSE42HV_BOOTMENU_VTX_AUTOTEST == 4
  if (!VtxOfferAvailable ()) {
    LogLine ("SSE42HV-BOOTMENU: vtx-autotest not offered (%a) - nothing written",
             mVtxResult.ReasonCode);
    VtxAutotestLogCmosNow ("after-refusal");
    LogLine ("SSE42HV-BOOTMENU: vtx-autotest done");
    CpuDeadLoop ();
  }
  //
  // Drop a write the plan actually changes.  Plan.Index[1] is the first
  // checksum byte by construction, but the arithmetic can leave that byte
  // unchanged (0x0053 + 0x80 = 0x00D3 keeps the high byte), and a dropped
  // no-op would still read back correctly - the restore arm would silently
  // become another happy-path run.  Pick the first changed checksum byte, and
  // fall back to the data byte, so this arm always fails the read-back.
  //
  {
    UINTN  Pick;

    mVtxCmosDropWriteIndex = mVtxResult.Plan.Index[0];
    for (Pick = 1; Pick < mVtxResult.Plan.Count; Pick++) {
      if (mVtxResult.Plan.New[Pick] != mVtxResult.Plan.Old[Pick]) {
        mVtxCmosDropWriteIndex = mVtxResult.Plan.Index[Pick];
        break;
      }
    }
  }
  LogLine (
    "SSE42HV-BOOTMENU: vtx-autotest RESTORE-FAULT dropping the write of byte 0x%02x",
    (UINT32)mVtxCmosDropWriteIndex
    );
  (VOID)VtxConfirmAndWrite ();
  VtxAutotestLogCmosNow ("after-restore-arm");
  LogLine ("SSE42HV-BOOTMENU: vtx-autotest done");
  CpuDeadLoop ();
#else
  if (!VtxOfferAvailable ()) {
    LogLine ("SSE42HV-BOOTMENU: vtx-autotest not offered (%a) - nothing written",
             mVtxResult.ReasonCode);
    if (mVtxReport[0] != 0) {
      LogLine ("SSE42HV-BOOTMENU: vtx-autotest report=%a", mVtxReport);
    }
    VtxAutotestLogCmosNow ("after-refusal");
    LogLine ("SSE42HV-BOOTMENU: vtx-autotest done");
    CpuDeadLoop ();
  }

  LogLine ("SSE42HV-BOOTMENU: vtx-autotest CONFIRM (mode 1)");
  (VOID)VtxConfirmAndWrite ();
  LogLine ("SSE42HV-BOOTMENU: vtx-autotest FAILED - the confirmation path returned");
  CpuDeadLoop ();
#endif
}
#endif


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
  UINT64      PhaseStart;
  UINT64      BootStart;

  mImageHandle = ImageHandle;
  mConIn       = SystemTable->ConIn;

  mConOut = SystemTable->ConOut;
  if ((mConOut != NULL) && !EFI_ERROR (mConOut->Reset (mConOut, FALSE))) {
    mConOutUsable = TRUE;
    mConOut->SetAttribute (mConOut, EFI_TEXT_ATTR (EFI_LIGHTGRAY, EFI_BLACK));
    mConOut->ClearScreen (mConOut);
  }

#if defined(SSE42HV_BOOTMENU_SERIAL_INIT)
  SerialInit ();
#endif

  LogLine ("SSE42HV-BOOTMENU: begin");
  MenuClockInit ();
  BootStart = MenuClockMs ();

#if defined(SSE42HV_BOOTMENU_NVF_AUTOTEST)
  //
  // Test-only: prove \EFIVAR.BIN persistence (boot-services and runtime
  // writes) before anything else, so the storage path is the only variable in
  // the measurement.  Never part of a shipped image.
  //
  NvfAutotest ();
#endif

  gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&mSelfImage);
  LoadSelfIdentity ();

  //
  // The installer copies the four boot files from the volume this application
  // was loaded from, so it is told that handle once, here.
  //
  InstallSetSelfVolume ((mSelfImage != NULL) ? mSelfImage->DeviceHandle : NULL);

  //
  // Persistent settings, from \SSE42HV\BOOTMENU.CFG on that same volume: the
  // medium this application was loaded from, not the target OS volume.  A
  // missing, unreadable or invalid file leaves the defaults in place; nothing
  // on this path can stop the boot.
  //
  ConfigLoad ();
  LogLine (
    "SSE42HV-BOOTMENU: config effective: timeout=%d default=%s",
    (UINT32)mConfigTimeout, mConfigDefaultText
    );

  //
  // 0. Font self-test.  The committed GfxPack blobs are decoded and hashed by
  //    the same decoder the host round-trip test links (hw/fonts/gfxdecode);
  //    the expected hashes came from the host reference decoder, so a blob
  //    that no longer matches its source stops the boot here instead of
  //    painting a wrong screen.  Fail closed, like the driver check below: it
  //    starts nothing and says why.
  //
  if (!Sse42HvBootGfxFontKat ()) {
    LogLine (
      "SSE42HV-BOOTMENU: fail closed - FONT SELF-TEST FAILED mask=0x%x",
      (UINT32)Sse42HvBootGfxFontKatFailures ()
      );
    PaintRow (ROW_TITLE, "  Sse42Hv Boot Manager - FONT SELF-TEST FAILED");
    SetMessage ("FONT SELF-TEST FAILED (mask 0x%x) - not starting anything",
                (UINT32)Sse42HvBootGfxFontKatFailures ());
    CpuDeadLoop ();
  }

  LogLine ("SSE42HV-BOOTMENU: font KAT passed - 2 faces, 190 glyphs decoded");

  //
  // 0b. Layout self-test.  The font KAT proves the blobs decode to the
  //     committed data; this proves the text renderer lays them out
  //     proportionally.  It measures "iiii" and "WWWW" through the same
  //     Sse42HvBootGfxTextWidth() the menu centres with, so a body face that
  //     advances by a constant cell (or a pen loop that ignores the decoded
  //     advance) stops the boot here instead of painting fixed spacing.
  //
  {
    UINT32  IiiiWidth;
    UINT32  WwwwWidth;

    if (!Sse42HvBootGfxLayoutKat (&IiiiWidth, &WwwwWidth)) {
      LogLine (
        "SSE42HV-BOOTMENU: fail closed - LAYOUT SELF-TEST FAILED iiii=%u px WWWW=%u px @1.0x",
        (UINT32)IiiiWidth,
        (UINT32)WwwwWidth
        );
      PaintRow (ROW_TITLE, "  Sse42Hv Boot Manager - LAYOUT SELF-TEST FAILED");
      SetMessage ("LAYOUT SELF-TEST FAILED (iiii=%u px, WWWW=%u px) - not starting anything",
                  (UINT32)IiiiWidth, (UINT32)WwwwWidth);
      CpuDeadLoop ();
    }

    LogLine (
      "SSE42HV-BOOTMENU: layout KAT passed - body face proportional, iiii=%u px WWWW=%u px @1.0x",
      (UINT32)IiiiWidth,
      (UINT32)WwwwWidth
      );
  }

  //
  // 0c. The live BIOS INT 13h first pass MUST run before StartHypervisor():
  //     the driver's entry point executes VMXON, and while the CPU is in VMX
  //     operation CR0.PE must stay set, so AsmThunk16 (which enters real mode
  //     by clearing CR0.PE) cannot be used afterwards.  This pass only asks
  //     AH=15h/41h/48h/08h and reads LBA 0 from a drive the BIOS claims; the
  //     re-enumeration resets are run from [D] and only while the hypervisor
  //     is not active.
  //
  PhaseStart = MenuClockMs ();
  Int13ProbeRun ();
#if defined(SSE42HV_BOOTMENU_INT13_PROBE)
  //
  // TEST BUILD ONLY: the reset/re-enumeration half.  It is safe here (before
  // VMXON) and is what the board photograph needs; the shipped build leaves
  // it out so no diagnostic can slow or disturb a production boot.
  //
  Int13ProbeReenumerate ();
#endif
  LogLine ("SSE42HV-BOOTMENU: int13 probe done=%d rows=%d reenum=%d %a",
           Int13ProbeDone () ? 1 : 0,
           (UINT32) Int13ProbeCount (),
           Int13ProbeReenumerated () ? 1 : 0,
           Int13ProbeStatus ());
  //
  // The number that answers "is the loader slow because of the BIOS?": the
  // shipped pass used to issue about five real-mode INT 13h calls on each of
  // TWENTY drive numbers, including the absent ones.  On a board whose USB
  // emulation runs in SMM every one of those is a system-management round trip.
  //
  LogLine (
    "SSE42HV-BOOTMENU: time int13probe=%dms thunk_calls=%d rows=%d",
    MenuElapsedMs (PhaseStart),
    (UINT32) Int13ProbeCallCount (),
    (UINT32) Int13ProbeCount ()
    );

  //
  // 1. Hypervisor first, exactly like the launcher this replaces.  A driver
  //    that is absent, cannot be loaded, or whose entry point returns an
  //    error does NOT stop the boot any more (v60, first real-hardware boot):
  //    the menu stays up so the read-only diagnosis can say WHY, and so the
  //    operator can still rescan, install/repair, read the support page and
  //    open the detail screen.  The timer will not boot a guest under a
  //    hypervisor that is not there, and Enter refuses; a guest is only started
  //    after the deliberate [O] then [Y] override, which costs the emulation.
  //
  PaintRow (ROW_TITLE, "  Sse42Hv Boot Manager - loading the hypervisor first");
  PhaseStart = MenuClockMs ();
  Status = StartHypervisor ();
  LogLine (
    "SSE42HV-BOOTMENU: time hypervisor=%dms status=%r",
    MenuElapsedMs (PhaseStart),
    Status
    );

  //
  // The read-only diagnosis, gathered whatever the driver did: the driver's
  // own refusal record (when it published one), CPUID, the guarded
  // IA32_FEATURE_CONTROL read, and the sentence the status block and the detail
  // screen show.  Before the first paint, so no screen can be photographed
  // without it.  (The media half is gathered by EnumerateEntries(), after the
  // list it describes exists.)
  //
  DiagGatherCpu ();
  DiagGatherDriverRefusal ();
  DiagBuildVerdict ();

  //
  // The virtualization offer is decided here, after the gate's verdict is
  // known and before the first paint.  VtxPrepare() is read-only (CPUID, the
  // two MSRs, the CMOS read, the ROM read + analysis); VtxBootReport() reads
  // the attempt marker a previous boot left and states the outcome.
  //
  PhaseStart = MenuClockMs ();
  VtxPrepare ();
  VtxBootReport ();
  LogLine ("SSE42HV-BOOTMENU: time vtx-prepare=%dms", MenuElapsedMs (PhaseStart));

  if (EFI_ERROR (Status)) {
    LogLine (
      "SSE42HV-BOOTMENU: hypervisor NOT ACTIVE (%r, 0x%lx) stage=%a cause=%a - "
      "the menu stays up so [D] can explain it",
      Status,
      (UINT64)Status,
      mDiagDriver.Stage,
      mDiagCause
      );
    PaintRow (ROW_MESSAGE, "  HYPERVISOR NOT ACTIVE - press [D] for the facts");
  } else {
    LogLine ("SSE42HV-BOOTMENU: driver ACTIVE - KAT passed, VMXON done, protocol installed");
  }

  //
  // 2. Status block: what the hypervisor actually did, then the media.
  //
  mTotalCpus   = 0;
  mEnabledCpus = 0;
  PhaseStart   = MenuClockMs ();
  AcpiScan (&mAcpiRevision, &mS3Armed, &mEnabledCpus);
  LogLine ("SSE42HV-BOOTMENU: time acpi-scan=%dms", MenuElapsedMs (PhaseStart));
  mTotalCpus = mEnabledCpus;

#if defined(SSE42HV_BOOTMENU_INSTALL_AUTOTEST)
  //
  // Test-only build: run the install / uninstall with no keyboard and halt.
  // Never part of a shipped image (the macro is only set by the GPT/ESP probe).
  //
  InstallAutotest ();
#endif

  //
  // Identity splash, only now: the driver is up and its status was checked, so
  // the splash cannot advertise a hypervisor that failed to start.  It is
  // bounded (MENU_SPLASH_MS) and any key skips it; the menu countdown below is
  // started afterwards and keeps its 10 s budget.
  //
  PhaseStart = MenuClockMs ();
  ShowSplash ();
  LogLine ("SSE42HV-BOOTMENU: time splash=%dms", MenuElapsedMs (PhaseStart));

  LogLine ("SSE42HV-BOOTMENU: cpus total=%d enabled=%d", (UINT32)mTotalCpus, (UINT32)mEnabledCpus);
  LogLine (
    "SSE42HV-BOOTMENU: s3=%a acpi_rev=%d",
    mS3Armed ? "armed" : "refused",
    (UINT32)mAcpiRevision
    );

  EnumerateEntries ();
  LogLine ("SSE42HV-BOOTMENU: entries=%d", (UINT32)mEntryCount);
  if (mEntryCount == 0) {
    //
    // The informational counterpart of the old fatal line.  It names the two
    // things the operator can still do, and the fact that nothing was started.
    // (`[D]` has the enumeration facts: EFI_BLOCK_IO versus SimpleFileSystem,
    // and what the block-device fallback scanner found.)
    //
    LogLine (
      "SSE42HV-BOOTMENU: no bootable media - nothing was started; the menu stays "
      "interactive (reboot with the medium inserted; R only re-walks); [D] shows what enumeration produced"
      );
  }

  ConfigResolveDefault ();
  PhaseStart = MenuClockMs ();
  ScanForBypass ();
  LogLine (
    "SSE42HV-BOOTMENU: time bypass-scan=%dms (reads the BOOTX64.EFI on each volume to compare it)",
    MenuElapsedMs (PhaseStart)
    );

#if defined(SSE42HV_BOOTMENU_USB_NATIVE_AUTOTEST)
  //
  // Test-only build: run the [U] path with no keyboard and halt, so a Bochs
  // arm can assert both the claim and the volume that appears afterwards.
  // Never part of a shipped image.
  //
  // With DIAG_AUTOTEST also defined, the same build carries the media page
  // under BOTH producers in one capture: a line snapshot before the claim (the
  // BIOS's Int13 view only) and the real [D] pages after it (Int13 and native
  // side by side).  The screen model, the paging and the 79-column fit are
  // exercised by the real ShowDiagnostics(), not by the snapshot.
  //
  LogLine ("SSE42HV-BOOTMENU: USB native AUTOTEST begin (test-only build)");
#if defined(SSE42HV_BOOTMENU_DIAG_AUTOTEST)
  DiagLogSnapshot ("before-claim");
#endif
#if defined(SSE42HV_BOOTMENU_USB_CLAIM_ONLY_AUTOTEST)
  //
  // Test-only variant for the emulator: claim + connect-until-stable, then
  // snapshot the media page WITHOUT the post-claim deep rescan and
  // enumeration.  Bochs' BOT model stalls in that rescan, which is a property
  // of the emulated device; the board completes it.  This variant still runs
  // the shipped claim path, and it is what proves the native BlockIo geometry
  // in Bochs.  Never part of a shipped image.
  //
  {
    SSE42HV_USB_CONNECT_REPORT  ClaimReport;
    UINTN                       Controllers;
    EFI_STATUS                  ClaimStatus;

    Controllers = 0;
    ZeroMem (&ClaimReport, sizeof (ClaimReport));
    //
    // This variant bypasses UsbNativeClaimAndRescan, so it owns the same
    // pre-claim snapshot and the same post-claim switch to the cached Int13
    // view that the production path takes.
    //
    DiagGatherMedia ();
    CopyMem (&mDiagPreClaim, &mDiagMedia, sizeof (mDiagPreClaim));
    mDiagPreClaimValid = TRUE;
    ClaimStatus = Sse42HvUsbNativeClaim (&Controllers, &ClaimReport);
    if (!EFI_ERROR (ClaimStatus)) {
      mDiagNativeClaimed = TRUE;
    }

    LogLine (
      "SSE42HV-BOOTMENU: USB native AUTOTEST claim-only status=%r controllers=%d "
      "stable=%d passes=%d usbio=%d blockio=%d",
      ClaimStatus,
      (UINT32)Controllers,
      ClaimReport.Stable ? 1 : 0,
      (UINT32)ClaimReport.Passes,
      (UINT32)ClaimReport.UsbIoHandles,
      (UINT32)ClaimReport.BlockIoHandles
      );
  }
#if defined(SSE42HV_BOOTMENU_DIAG_AUTOTEST)
  DiagLogSnapshot ("after-claim");
#endif
#else
  UsbNativeClaimAndRescan ();
  LogLine ("SSE42HV-BOOTMENU: USB native AUTOTEST end entries=%d", (UINT32)mEntryCount);
#if defined(SSE42HV_BOOTMENU_DIAG_AUTOTEST)
  LogLine ("SSE42HV-BOOTMENU: USB native AUTOTEST post-claim diag screen");
  ShowDiagnostics ();
#endif
#endif
  CpuDeadLoop ();
#endif

#if defined(SSE42HV_BOOTMENU_DIAG_AUTOTEST)
  //
  // Test-only build: open the `D` screen with no keyboard, log every line it
  // shows, and halt.  Proves the screen model, the paging and the 79-column
  // fit headlessly.  Never part of a shipped image.
  //
  ShowDiagnostics ();
#endif

#if defined(SSE42HV_BOOTMENU_SETTINGS_PROOF)
  //
  // Test-only: paint the settings screen with the values that were loaded, so
  // a Bochs capture can show it without a keyboard (this firmware's console
  // does not accept the emulator's injected scancodes).  The screen and the
  // save path are the shipped code; only the key loop is skipped.  Never part
  // of a shipped image.
  //
  AsciiSPrint (
    mSettingsStatus,
    sizeof (mSettingsStatus),
    "proof build: values shown are the ones loaded from the configuration file"
    );
  mSettingsStatusStyle = INSTALL_STYLE_DIM;
  SettingsBuildScreen ();
  InstallPaint ();
  LogLine (
    "SSE42HV-BOOTMENU: settings-proof painted timeout=%d default=%s resolved=%d entries=%d",
    (UINT32)mConfigTimeout, mConfigDefaultText,
    (UINT32)mConfigDefaultIndex, (UINT32)mEntryCount
    );
  CpuDeadLoop ();
#endif

#if defined(SSE42HV_BOOTMENU_CONFIG_AUTOTEST)
  //
  // Test-only build: prove the configuration round trip with no keyboard and
  // halt.  Never part of a shipped image (the macro is only set by the probe).
  //
  ConfigAutotest ();
#endif

#if defined(SSE42HV_BOOTMENU_VTX_AUTOTEST)
  //
  // Test-only build: run the enable-virtualization flow with no keyboard so a
  // Bochs arm can assert the decision, the derived text, the checksum verify,
  // the write and the cold reset.  Never part of a shipped image.
  //
  VtxAutotest ();
#endif

#if defined(SSE42HV_BOOTMENU_RESCAN_PROOF)
  //
  // Test-only build: measure the open-handle case of the deep rescan on this
  // firmware and halt.  Never part of a shipped image (the macro is only set
  // by the build that asks for it).
  //
  RescanProof ();
#endif

  //
  // 3. Menu.  It keeps running: the only ways out are a loader taking the
  //    machine over, or the operator switching the machine off.  There is no
  //    `Halted` state any more.
  //
  LogLine (
    "SSE42HV-BOOTMENU: time total-to-menu=%dms (this application's own work; "
    "the firmware's POST and DUET's BDS are not included)",
    MenuElapsedMs (BootStart)
    );
  RunMenu ();

  CpuDeadLoop ();
  return EFI_SUCCESS;
}
