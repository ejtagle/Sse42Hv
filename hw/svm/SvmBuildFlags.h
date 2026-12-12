/** @file
  Build policy for the two back-ends.

  This is a committed default, not a generated file.  It exists because EDK II
  build flags are global to the module: passing -DSSE42HV_SVM_LAUNCH=1 on every
  compiler command line makes clang warn "argument unused" in the dozens of
  translation units that never include Svm.h, and this project treats a warning
  as a build failure.

  ONE IMAGE, BOTH BACK-ENDS (2026-12-12).  The driver used to be built either
  with the AMD-V backend compiled out (the old SSE42HV_SVM_BACKEND=0 "shipped
  profile") or with it compiled in for a bring-up run.  That is gone: the
  shipped image carries BOTH back-ends and the CPU gate picks one at runtime
  from the CPUID vendor string (Sse42HvBackend.h, DxeMain.c ShouldRunHere()).

    SSE42HV_SVM_LAUNCH    1 = assemble the VMRUN/VMLOAD/VMSAVE/STGI/CLGI
                              wrappers and the launch machinery.  Must be 1:
                              the shipped profile contains the SVM backend.
                              This is a BUILD INTEGRITY ASSERTION, not an
                              option: no profile may set it to 0.
    SSE42HV_SVM_SELFTEST  0 = the M1/M2/M3a/M3b/M3c/EVENTINJ/decode evidence
                              cascade does NOT run on a normal boot.
                          1 = run it from the gate before installing.  This is
                              the evidence build (build-profiles.ps1
                              -SvmSelftest); it proves the backend on a Bochs
                              K8 and is never part of a shipped profile's
                              runtime cost.

  SSE42HV_SVM_BACKEND was DELETED on 2026-12-12.  It was pinned to 1 by the
  same #error as SSE42HV_SVM_LAUNCH, and its only uses in the tree were one
  term of an OR that the other term already made TRUE and one DEBUG() field,
  so no build could behave differently with it 0.  A second flag for the same
  invariant is not a second safety net; it is a second thing a reader has to
  prove dead.

  The invariant this file enforces at compile time is "one image, both
  back-ends": a build that tries to drop the AMD-V backend is a configuration
  error, not a profile.  The runtime invariant - neither back-end executes on
  the wrong vendor - is enforced in code (Sse42HvBackend.h) and asserted by the
  two-model rig gate (docs/CI.md, .github/workflows/rig.yml boot-amd).

  Diagnostic-only switches.  Both default to 0: a shipped image built from this
  tree contains neither.  They exist so the evidence for section 15.12.5 (the
  general GIF re-arm and the 864 -> 810 delta) is reproducible from source
  instead of having been produced by a hand-edited tree.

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

#ifndef SSE42HV_SVM_LAUNCH
#define SSE42HV_SVM_LAUNCH   1
#endif

#ifndef SSE42HV_SVM_SELFTEST
#define SSE42HV_SVM_SELFTEST 0
#endif

//
// One image, both back-ends: a build that drops the backend is a configuration
// error.  If a future bring-up really needs the old "0 SVM instructions"
// profile, it must say so in a new file and update the invariant in AGENTS.md,
// docs/CAPABILITIES.md and docs/CI.md in the same commit - not silently here.
//
// The separate "SELFTEST requires LAUNCH" #error is gone too: LAUNCH is
// already required to be 1 above, so the condition could never be true.
//
#if !SSE42HV_SVM_LAUNCH
#error "one image carries both back-ends: SSE42HV_SVM_LAUNCH must be 1"
#endif

#ifndef SSE42HV_SVM_GIF_SELFTEST
#define SSE42HV_SVM_GIF_SELFTEST   0
#endif

#ifndef SSE42HV_SVM_IO_HISTOGRAM
#define SSE42HV_SVM_IO_HISTOGRAM   0
#endif

//
// Control build only: 1 = SvmDisable() does NOT re-arm GIF, reproducing the
// pre-fix BSP state on purpose.  The 864 fingerprint and the "the tick is held"
// half of the mechanism proof come from a run of this build.  Never 1 in a
// shipped, launch or evidence image.
//
#ifndef SSE42HV_SVM_CONTROL_NO_REARM
#define SSE42HV_SVM_CONTROL_NO_REARM 0
#endif

#endif // __SSE42HV_SVM_BUILD_FLAGS_H__
