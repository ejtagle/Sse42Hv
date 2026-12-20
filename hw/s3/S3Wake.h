/** @file
  The backend-neutral contract between the S3 arming/entry path (S3Resume.c),
  the two hypervisor backends (VT-x and AMD-V/SVM) and the wake stub.

  WHY THIS FILE EXISTS
  ====================
  The FACS waking-vector hook is ONE mechanism, not one per backend: at S3
  entry the driver reads the guest's own Firmware_Waking_Vector and
  X_Firmware_Waking_Vector, stashes them, publishes its own below-1-MiB stub as
  the 32-bit real-mode Firmware_Waking_Vector and zeroes the 64-bit X vector,
  and lets the real SLP_EN OUT reach the chipset.  On resume the platform
  restarts the BSP in real mode at that stub; the stub rebuilds the hypervisor
  from the reset state and then ENTERS the guest at the stashed vector.  The
  instruction that was executing before the sleep is never resumed: the package
  reset destroyed the non-architectural state, so "resuming the #VMEXIT" would
  be emulating something that never happens.

  The stub is 16-bit real-mode code, so the FACS must select the real-mode
  transfer: a non-zero X_FIRMWARE_WAKING_VECTOR makes ACPI 2.0+ firmware (OVMF's
  S3Resume2Pei / BootScriptExecutorDxe) enter in 32-bit protected mode
  (AsmDisablePaging64, CS=0x10), where the stub's first `movw %ax,%ss` loads a
  code selector into SS and #GPs.  Measured on the flat WinPE AMD-V wake chain;
  see S3WakeChainPublishEx in S3Resume.c.

  The mechanism is identical for both backends.  What differs is only how the
  stub rebuilds the CPU: VMXON/VMPTRLD/VMLAUNCH (Intel VT-x) or
  VM_CR/EFER.SVME/VM_HSAVE_PA/VMRUN (AMD-V).  So the S3 policy stays in
  S3Resume.c and the backend supplies four values (identity PML4, CR0, CR4 and
  the C entry in the relocated copy) plus its own C entry implementation.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef __S3_WAKE_H__
#define __S3_WAKE_H__

#include <Uefi.h>

//
// The backend tag written into the wake block (S3_WB_BACKEND).  The stub reads
// it after the platform reset to decide which rebuild path to run.  It is a
// value, not a symbol: the stub must not call into backend code before the
// hypervisor exists.
//
#define S3_WAKE_BACKEND_VMX  1u
#define S3_WAKE_BACKEND_SVM  2u

//
// Wake-page / wake-block ABI.
//
// The block lives in the reserved < 1 MiB wake page and survives the platform
// reset.  Its offsets are shared by the S3Resume.c writer, the 16-bit stub
// (which addresses it with DS = CS) and the AMD-V wake entry (which reads the
// backend tag and the stashed vectors back out), so the layout is defined ONCE
// here.  Layout changes are dangerous in a way the compiler cannot check: a
// field that moves past the block's 0x80-byte window overlaps the GDT that the
// 16-bit stage loads.
//
#define S3_WAKE_BLOCK_OFF       0x0200
#define S3_WB_MAGIC_LO          0x00    ///< UINT32 'S','3','W','K'
#define S3_WB_MAGIC_HI          0x04    ///< UINT32 'B','L','K','1'
#define S3_WB_OSVECTOR          0x08    ///< UINT32 the guest's 32-bit waking vector
#define S3_WB_OSVEC64           0x0C    ///< UINT32 low half of the 64-bit vector
#define S3_WB_PAGE              0x10    ///< UINT64 this page (physical == virtual)
#define S3_WB_PML4              0x18    ///< UINT64 identity PML4 the stub loads
#define S3_WB_PDPT32            0x20    ///< UINT64 32-bit PAE PDPT (VT-x VM86 guest)
#define S3_WB_VMXON             0x28    ///< UINT64 BSP VMXON region (VT-x)
#define S3_WB_VMCS              0x30    ///< UINT64 BSP VMCS (VT-x)
#define S3_WB_FACS              0x38    ///< UINT64 FACS physical address
#define S3_WB_CENTRY            0x40    ///< UINT64 relocated S3WakeChainEntry
#define S3_WB_CR0               0x48    ///< UINT64 CR0 for the 16-bit stage
#define S3_WB_CR4               0x50    ///< UINT64 CR4 for the 16-bit stage
#define S3_WB_CPUCOUNT          0x58    ///< UINT32
#define S3_WB_BACKEND           0x5C    ///< UINT32 S3_WAKE_BACKEND_VMX|_SVM
#define S3_WB_REARM_FAIL        0x60    ///< UINT64 'S3RF'|step|detail
#define S3_WB_OSVEC32_RAW       0x68    ///< UINT64 the guest's own FIRMWARE_WAKING_VECTOR
#define S3_WB_OSVEC64_RAW       0x70    ///< UINT64 the guest's own X_FIRMWARE_WAKING_VECTOR

#define S3_WB_MAGIC_LO_VAL      0x4B573353u   ///< 'S','3','W','K' little-endian
#define S3_WB_MAGIC_HI_VAL      0x314B4C42u   ///< 'B','L','K','1' little-endian
#define S3_REARM_FAIL_MAGIC     0x5333524600000000ULL   // 'S','3','R','F'

/**
  The C entry the 64-bit stage of the wake stub calls (S3Resume.c).

  Declared here because the AMD-V S3 entry handler publishes its relocated-copy
  address into the wake block.
**/
VOID
EFIAPI
S3WakeChainEntry (
  IN UINTN  WakePage
  );

//
// Everything the wake chain needs, captured in the ORIGINAL image at arming
// time and published into the relocated image copy (which is where the SLP_EN
// trap and the wake entry actually run).  A plain-data struct on purpose: one
// SvmHostSyncScalar()/VmxHostSyncScalar() publishes all of it, and a field
// added here cannot be forgotten at one of the two sync sites without also
// being absent from the other.
//
typedef struct {
  UINT64  WakePagePa;       ///< the < 1 MiB page holding the stub + block
  UINT64  Pml4Pa;           ///< identity PML4 the 16-bit stage switches to
  UINT64  FacsPa;           ///< cached FACS physical address (0 = none)
  UINT32  FacsLength;       ///< FACS length (the X_ field gate)
  UINT32  FacsVersion;      ///< FACS version
  UINT32  NumCpus;          ///< CPUs the S3 entry must park / the guest sees
  UINT32  WakeChain;        ///< TRUE: this boot is armed for the FACS chain
  UINT32  Armed;            ///< TRUE: an S3-typed SLP_EN write may sleep
  UINT32  S3Found;          ///< the ACPI scan saw a \_S3 definition
  UINT32  S3SlpTypValid;    ///< the learned \_S3 SLP_TYP is usable
  UINT32  S3SlpTyp;
  UINT32  S5SlpTypValid;
  UINT32  S5SlpTyp;
  UINT32  SleepTrusted;     ///< the ACPI sleep picture was proven
  UINT32  Pm1aPort;         ///< the PM1a_CNT port the trap covers
  UINT32  Pm1bPort;
} S3_ARM_STATE;

/**
  Publish the wake block and patch the guest's FACS.

  Shared by both backends and by both S3-entry paths (the VT-x I/O-exit
  handler and the SVM I/O-exit handler).  It:
    1. reads the guest's own Firmware_Waking_Vector (FACS+0x0C) and, when the
       FACS advertises it, X_Firmware_Waking_Vector (FACS+0x18);
    2. stashes BOTH raw values in the wake block;
    3. writes the stub's address to Firmware_Waking_Vector (FACS+0x0C) and
       CLEARS X_Firmware_Waking_Vector (FACS+0x18), so the firmware takes the
       16-bit real-mode transfer the stub is built for (a non-zero X vector
       selects the 32-bit protected-mode transfer and faults the stub's first
       SS load - measured, see S3Resume.c);
    4. fills the block with everything the post-reset stub needs;
    5. flushes caches, so the stub and the block are in DRAM before the
       platform cuts power.

  @param[in] State     Arm state (must name a wake page and a FACS).
  @param[in] Backend   S3_WAKE_BACKEND_VMX or S3_WAKE_BACKEND_SVM.
  @param[in] Pml4Pa    Identity PML4 the stub loads.
  @param[in] Cr0       CR0 the 16-bit stage loads.
  @param[in] Cr4       CR4 the 16-bit stage loads.
  @param[in] CEntryPa  The relocated-copy address of S3WakeChainEntry.

  @retval TRUE   the stub is published; the caller may execute the real OUT.
  @retval FALSE  nothing serviceable; the caller must NOT sleep (it drops the
                 write and resumes the guest, which is the refusal contract).
**/
BOOLEAN
S3WakeChainPublishEx (
  IN CONST S3_ARM_STATE  *State,
  IN UINT32               Backend,
  IN UINT64               Pml4Pa,
  IN UINT64               Cr0,
  IN UINT64               Cr4,
  IN UINTN                CEntryPa
  );

/**
  Copy the arm state out of S3Resume.c's file-scope state.

  @param[out] State  Receives the current arm state.
**/
VOID
S3GetArmState (
  OUT S3_ARM_STATE  *State
  );

/**
  Publish S3Resume.c's arm state into the AMD-V relocated image copy.

  Defined in hw/svm/SvmS3.c; a no-op in every build without the AMD-V launch
  machinery.  The copy is made at driver entry and S3ResumePrepare runs after
  it, so without this call the copy's arm state stays zero and the SLP_EN trap
  (which runs from the copy) would have nothing to publish.
**/
VOID
S3SvmSyncArmState (
  VOID
  );

/**
  TRUE when the AMD-V deferred launch is armed and will own this boot.

  The S3 policy uses it to take the FACS wake-chain arming instead of a PI
  boot-script dispatch: on AMD-V there is no boot script to re-arm VMRUN.
  Always FALSE in a build without the AMD-V launch machinery, which is why the
  shipped (VT-x) path is unaffected.
**/
BOOLEAN
S3SvmLaunchArmed (
  VOID
  );

/**
  TRUE when the AMD-V AP park is prepared for exactly this many CPUs.

  The park itself runs at ExitBootServices; this is the arming-time proof that
  every AP was pre-staged and that the low-memory park stub exists, so the S3
  entry (and the resume re-park) have something to restart.
**/
BOOLEAN
S3SvmParkReady (
  IN UINTN  NumCpus
  );

/**
  The AMD-V identity PML4 physical address (0 when the backend did not build
  one).  The wake block carries it so the post-reset 16-bit stage can switch to
  long mode on the RIGHT identity map: the two backends build their own.
**/
UINT64
S3SvmIdentityPml4 (
  VOID
  );

/**
  The SLP_EN exit is not resumed: run the AMD-V wake entry, if this boot armed
  the wake chain for AMD-V.
**/
BOOLEAN
S3SvmWakeEntry (
  IN UINTN  WakePage
  );

/**
  The sleep-write classification, as seen by a backend.  Values are pinned to
  the AcpiSleep.c classifier by a static assertion in S3Resume.c; this header
  does not include Internal.h, so the AMD-V device code does not have to pull
  the VMX type graph in to ask one question.
**/
#define S3_SLEEP_NONE    0u   ///< ordinary PM1 write: forward
#define S3_SLEEP_S3      1u   ///< learned S3 with SLP_EN: the S3 path
#define S3_SLEEP_S5      2u   ///< learned S5 with SLP_EN: power off
#define S3_SLEEP_REFUSE  3u   ///< unknown SLP_EN: drop, never forward

/**
  Classify one PM1_CNT write against this boot's arm state.

  @param[in] Value16  The reconstructed 2-byte PM1_CNT value.
  @param[in] State    The arm state.

  @return S3_SLEEP_NONE, S3_SLEEP_S3, S3_SLEEP_S5 or S3_SLEEP_REFUSE.
**/
UINT32
S3ClassifySleepWrite (
  IN UINT16               Value16,
  IN CONST S3_ARM_STATE  *State
  );

/**
  Apply the ACPI S3 policy from the FINAL armed state (rename \_S3 out when
  disarmed) and perform the disarmed fail-closed check.

  @param[in] Armed  TRUE to keep S3 offered; FALSE to remove it.
**/
VOID
S3ApplyAcpiPolicy (
  IN BOOLEAN  Armed
  );

/**
  Record a permanent fail-closed marker in the wake block and print it.

  The wake path runs after the reset with no boot services and no filesystem;
  the block lives in reserved RAM and survives the next reset, so "S3RF"|step|
  detail is the only durable record of where a failed resume stopped.

  @param[in] WakePage  Physical (== virtual) address of the wake page.
  @param[in] Step      The failed step (see the call sites).
  @param[in] Detail    The error/status value that step observed.
**/
VOID
S3WakeBlockMarkFailure (
  IN UINTN   WakePage,
  IN UINT32  Step,
  IN UINT64  Detail
  );

#endif // __S3_WAKE_H__
