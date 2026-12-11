/** @file
  The AMD-V (SVM) S3 entry, resume and AP re-park path.

  READ THIS BEFORE CHANGING ANYTHING HERE
  ======================================
  S3 is a REAL PACKAGE RESET, not a VM exit that returns.  On the way down the
  platform powers off; on the way up it restarts the BSP in real mode at the
  FACS waking vector, exactly like a cold reset except that DRAM survives.
  Every piece of non-architectural state is GONE: EFER.SVME, VM_CR, VM_HSAVE_PA,
  DR0-DR3, the LAPIC, the host GDTR/IDTR.  VMCBs, HSAVE pages, IOPM/MSRPM maps,
  the guest's saved image and the relocated driver copy survive in RAM.

  So the S3 OUT is never "resumed", and nothing here pretends otherwise:
    * S3Resume.c's hook publishes OUR stub as the platform's waking vector and
      the caller executes the real OUT (the machine powers down);
    * after the reset this file rebuilds SVM from scratch and VMRUNs the guest
      at the vector the guest itself had published, in the mode a real reset
      entry would have (real mode);
    * every AP is re-parked BEFORE that VMRUN, using the same low-memory park
      stub the ExitBootServices park used (the EBS wrapper does not run again);
    * the VV capture cache is invalidated: it was learned against the pre-sleep
      trampoline, and the guest's resume code may rebuild or move it.

  A failure anywhere is FAIL-CLOSED: print the step, halt.  Never run the OS on
  bare metal with the hypervisor's CPUID promises.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef __SVM_S3_H__
#define __SVM_S3_H__

#include <Uefi.h>

/**
  TRUE when the port is one of the PM1_CNT registers the S3 policy traps.

  Consulted by the IOPM policy encoder and by the I/O exit handler, so the map
  and the handler can never disagree about whether a port is a sleep register.
**/
BOOLEAN
SvmS3IsSleepPort (
  IN UINT16  Port
  );

/**
  One intercepted OUT to a PM1_CNT register.

  Classifies the write exactly like the VT-x handler (the same
  Sse42HvAcpiClassifySleepWrite call, the same inputs), then:
    * S3 armed and serviceable: publishes the FACS stub (S3WakeChainPublishEx)
      and executes the real OUT from host mode - the machine powers down and
      this never returns.  The #VMEXIT is NOT resumed;
    * S3 disarmed / unserviceable: DROPS the write (never reaches the chipset)
      and returns EFI_SUCCESS so the caller resumes the guest;
    * S5: BSP SVM off and the real OUT (the next boot is cold);
    * anything else: returns EFI_UNSUPPORTED so the caller forwards the access
      exactly (port, width, value).

  The handler deliberately does NOT touch the guest's RIP or the I/O counters:
  the caller's normal tail does both for the drop and forward paths, exactly
  once, so a drop cannot double-advance and a forward cannot be skipped.

  @param[in] VcpuVirtual  The current VCPU.
  @param[in] Guest        Spilled guest state.
  @param[in] Port         The PM1 port (PM1a or PM1b).
  @param[in] Size         Access width in bytes.
  @param[in] Value        The value the guest wrote.

  @retval EFI_SUCCESS      Handled: the write was dropped or the machine slept.
  @retval EFI_UNSUPPORTED  Not a sleep write: forward the access exactly.
  @retval EFI_DEVICE_ERROR The write could not be handled; stop the run.
**/
EFI_STATUS
SvmS3HandleSleepWrite (
  IN OUT VOID    *VcpuVirtual,
  IN OUT VOID    *Guest,
  IN     UINT16   Port,
  IN     UINT32   Size,
  IN     UINT64   Value
  );

/**
  Publish the AMD-V arm state in the relocated image copy.

  Called from S3Resume.c after every arming/policy change.  A no-op before the
  copy exists and in builds without the AMD-V launch machinery.
**/
VOID
S3SvmSyncArmState (
  VOID
  );

/**
  Called at ExitBootServices, as the launch guest, after the AP park.

  Decides the FINAL armed state (the PI-path policy application never runs on
  this backend), adds the learned PM1_CNT ports to the BSP's IOPM, publishes
  S3Armed and applies the ACPI S3 policy from that state.
**/
VOID
SvmS3GuestFinalize (
  VOID
  );

/**
  Re-run the AP park after the S3 reset and invalidate the VV capture cache.

  Implemented in SvmAp.c (it owns the stub/status pages); this is the entry the
  wake path calls before it VMRUNs the guest.

  @retval TRUE  every AP was parked again.
  @retval FALSE a park failed; the caller must fail closed.
**/
BOOLEAN
SvmApS3Repark (
  VOID
  );

/**
  TRUE when the AMD-V AP park was prepared for exactly this many CPUs.

  Defined in SvmAp.c, which owns the park stub/status pages.
**/
BOOLEAN
SvmApIsParkPrepared (
  IN UINTN  NumCpus
  );

/**
  Publish the park's scalars into the relocated image copy (SvmAp.c).

  Called from SvmS3GuestFinalize, which runs in the ORIGINAL image; the S3
  wake entry re-parks from the COPY and needs the stub page, the APIC-id table
  and the status-page addresses published before ExitBootServices ends.
**/
VOID
SvmApS3SyncState (
  VOID
  );

/**
  Invalidate everything the VV (SIPI vector) capture learned before the sleep,
  and forget the parked mask.  The trampoline may have moved, so a cached VV is
  not evidence about the resumed guest.
**/
VOID
SvmApS3InvalidateCache (
  VOID
  );

#endif // __SVM_S3_H__
