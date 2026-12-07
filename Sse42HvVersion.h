/** @file
  Build identity shared by the driver and the boot manager.

  Two parts, deliberately separate:

    * SSE42HV_VERSION_BASE is a static phase label.  It is not a release
      number: the project does not tag releases, and inventing a semver that no
      commit can be checked against is exactly what the banner must not do.
      0.59 is the newest phase label written into this tree
      (docs/V59_AUDIT_AND_GFX_PANIC.md); bump it in the same commit as the next
      phase note.
    * SSE42HV_BUILD_COMMIT is the traceable identity.  The CI/release build
      scripts (`.github/scripts/build-profiles.ps1` and
      `build-bootmenu.ps1`) generate Sse42HvBuildId.h from
      `git rev-parse --short HEAD` in the staged package directory.  A local
      build that does not run those scripts has no generated header and says
      "unversioned" rather than lying.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef SSE42HV_VERSION_H_
#define SSE42HV_VERSION_H_

//
// Generated at build time by the CI/release staging steps.  __has_include is
// supported by both compilers this tree uses (clang/CLANGPDB and gcc); the
// guard keeps an older preprocessor from failing the build outright.
//
#if defined(__has_include)
# if __has_include("Sse42HvBuildId.h")
#  include "Sse42HvBuildId.h"
# endif
#endif

#ifndef SSE42HV_BUILD_COMMIT
#define SSE42HV_BUILD_COMMIT  "unversioned"
#endif

#define SSE42HV_VERSION_BASE    "0.59"
#define SSE42HV_VERSION_STRING  SSE42HV_VERSION_BASE " build " SSE42HV_BUILD_COMMIT

//
// One-line identity used by the driver's DEBUG mirror and the boot manager's
// splash/log.  Keep the project name, the Ko-fi URL and the copyright holder
// contiguous and unchanged: .github/scripts/assert-banner.ps1 greps the built
// PE images for them.
//
#define SSE42HV_PROJECT_NAME        "Sse42HvDxe"
#define SSE42HV_PROJECT_SUMMARY     "software-emulated SSE4.2/POPCNT/XSAVE for Intel Core 2"
#define SSE42HV_COPYRIGHT_HOLDER    "Eduardo Jose Tagle"
#define SSE42HV_COPYRIGHT_LINE      "Copyright (c) 2026 Eduardo Jose Tagle"
#define SSE42HV_SUPPORT_URL         "https://ko-fi.com/ejtagle"

#endif // SSE42HV_VERSION_H_
