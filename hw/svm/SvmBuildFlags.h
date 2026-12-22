/** @file
  Build policy for the two back-ends.

  This is a committed default, not a generated file.

  ONE IMAGE, BOTH BACK-ENDS.  The driver carries BOTH back-ends in every build
  and the CPU gate picks one at runtime from the CPUID vendor string
  (Sse42HvBackend.h, DxeMain.c ShouldRunHere()).  The AMD-V backend is compiled
  in unconditionally: there is NO switch for it.  (The old SSE42HV_SVM_LAUNCH
  and SSE42HV_SVM_BACKEND flags were removed - a build could never set them to
  0, so they were not options.  The shipped image's exactly-8 SVM instructions
  are asserted by svm-profiles.yml.)

  The runtime invariant - neither back-end executes on the wrong vendor - is
  enforced in code (Sse42HvBackend.h) and asserted by the two-model rig gate
  (docs/CI.md, .github/workflows/rig.yml boot-amd).

  The switches below are DIAGNOSTIC only and default to 0: a shipped image
  built from this tree contains none of their probes.

    SSE42HV_SVM_SELFTEST  0 = the M1/M2/M3a/M3b/M3c/EVENTINJ/decode evidence
                              cascade does NOT run on a normal boot.
                          1 = run it from the gate before installing.  This is
                              the evidence build (build-profiles.ps1
                              -SvmSelftest); it proves the backend on a Bochs
                              K8 and is never part of a shipped profile's
                              runtime cost.

    SSE42HV_SVM_GIF_SELFTEST   1 = after the last SVM test, run a timer-event
                                   probe three times: as left by the re-arm,
                                   after a deliberate CLGI (the pre-fix state),
                                   and after the next STGI.

    SSE42HV_SVM_IO_HISTOGRAM   1 = bucket the launch's I/O exits by
                                   (port, guest RIP) and print the buckets at
                                   the M3 marker.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef __SSE42HV_SVM_BUILD_FLAGS_H__
#define __SSE42HV_SVM_BUILD_FLAGS_H__

#ifndef SSE42HV_SVM_SELFTEST
#define SSE42HV_SVM_SELFTEST 0
#endif

#ifndef SSE42HV_SVM_GIF_SELFTEST
#define SSE42HV_SVM_GIF_SELFTEST   0
#endif

#ifndef SSE42HV_SVM_IO_HISTOGRAM
#define SSE42HV_SVM_IO_HISTOGRAM   0
#endif

//
// Control build only: 1 = SvmDisable() does NOT re-arm GIF, reproducing the
// pre-fix BSP state on purpose.  The 864 fingerprint and "the tick is held"
// half of the mechanism proof come from a run of this build.  Never 1 in a
// shipped or evidence image.
//
#ifndef SSE42HV_SVM_CONTROL_NO_REARM
#define SSE42HV_SVM_CONTROL_NO_REARM 0
#endif

#endif // __SSE42HV_SVM_BUILD_FLAGS_H__
