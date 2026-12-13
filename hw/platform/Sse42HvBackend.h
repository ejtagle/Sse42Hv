/** @file
  Runtime back-end selection: one image, both back-ends.

  This file is the single place that answers "which backend runs on THIS
  CPU".  The image always contains the Intel VT-x path and the AMD-V/SVM path
  (both are compiled in unconditionally; see hw/svm/SvmBuildFlags.h).  The
  decision is taken once, at driver entry, from the CPUID vendor string and the
  per-vendor capability probe:

    GenuineIntel -> the VT-x path;  the SVM path is never entered.
    AuthenticAMD -> the SVM path;   the VT-x path is never entered.
    neither      -> a named, fail-closed refusal; the machine boots natively.

  "Never entered" is not a comment: each back-end's entry point re-checks the
  selection and refuses by name when it is called without it (Vmx.c
  VmxInitializeForCpu, hw/svm/Svm.c SvmEnable), and the evidence counters below
  are logged at the launch so a run records that the other back-end's entry
  point was never reached.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef __SSE42HV_BACKEND_H__
#define __SSE42HV_BACKEND_H__

typedef enum {
  Sse42HvBackendNone = 0,  ///< no decision yet (before the CPU gate)
  Sse42HvBackendVmx,       ///< GenuineIntel with usable VT-x
  Sse42HvBackendSvm        ///< AuthenticAMD with usable AMD-V/SVM
} SSE42HV_BACKEND;

/**
  The back-end the CPU gate selected.  Sse42HvBackendNone until ShouldRunHere()
  has run; written once, read by both back-ends' entry points.
**/
extern SSE42HV_BACKEND  gSse42HvBackend;

/**
  Evidence: how often each back-end's entry point has been reached.

  These are counted at the one call site that actually commits the CPU to a
  back-end (VmxInitializeForCpu -> VMXON/VMLAUNCH; SvmEnable -> EFER.SVME and
  the first VMRUN).  A run logs them at the launch, so "the SVM path did not
  execute on Intel" and "the VMX path did not execute on AMD" are measured
  facts in the log, not an inference from the source.
**/
extern volatile UINT32  gSse42HvVmxEntryCalls;
extern volatile UINT32  gSse42HvSvmEntryCalls;

/**
  One-word name of a backend selection, for the gate and launch evidence lines.
**/
CONST CHAR8 *
Sse42HvBackendName (
  IN SSE42HV_BACKEND  Backend
  );

/**
  Log the selection and the two evidence counters.  Called once by the CPU gate
  and again at the launch, so both the decision and the outcome are on the wire.
**/
VOID
Sse42HvBackendLog (
  IN CONST CHAR8  *Where
  );

#endif // __SSE42HV_BACKEND_H__
