/** @file
  Build policy for the AMD-V (SVM) backend.

  This is a committed default, not a generated file.  It exists because EDK II
  build flags are global to the module: passing -DSSE42HV_SVM_LAUNCH=0 on every
  compiler command line makes clang warn "argument unused" in the dozens of
  translation units that never include Svm.h, and this project treats a warning
  as a build failure.  The bring-up scripts therefore rewrite the *staged* copy
  of this header (see .github/scripts/build-profiles.ps1 -SvmLaunch and
  prepare-ovmf.ps1 -SvmLaunch) and leave the compiler flags alone.

  SSE42HV_SVM_LAUNCH   0 = detection + fail-closed gate only (release).
                       1 = assemble the VMRUN/VMLOAD/VMSAVE/STGI/CLGI wrappers
                           and run the minimal VMRUN test from the AMD gate.
                           Never 1 in a shipped profile.

  SSE42HV_SVM_BACKEND  0 = no installable AMD-V backend yet: the gate refuses
                           on AMD even when the hardware is usable, and names
                           that fact in the refusal record.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef __SSE42HV_SVM_BUILD_FLAGS_H__
#define __SSE42HV_SVM_BUILD_FLAGS_H__

#ifndef SSE42HV_SVM_LAUNCH
#define SSE42HV_SVM_LAUNCH   0
#endif

#ifndef SSE42HV_SVM_BACKEND
#define SSE42HV_SVM_BACKEND  0
#endif

//
// A backend without the launch machinery is a configuration error, not a
// degraded build: the backend's first job is to execute VMRUN.  Fail closed at
// compile time if someone sets the impossible combination.
//
#if SSE42HV_SVM_BACKEND && !SSE42HV_SVM_LAUNCH
#error "SSE42HV_SVM_BACKEND=1 requires SSE42HV_SVM_LAUNCH=1"
#endif

#endif // __SSE42HV_SVM_BUILD_FLAGS_H__
