/** @file
  Size and symbol of the boot manager's JPEG logo.  See Sse42HvLogoJpeg.c.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef SSE42HV_LOGO_JPEG_H_
#define SSE42HV_LOGO_JPEG_H_

#include <Uefi.h>

#define SSE42HV_LOGO_JPEG_WIDTH   256u
#define SSE42HV_LOGO_JPEG_HEIGHT  256u
#define SSE42HV_LOGO_JPEG_BYTES   18249u

extern CONST UINT8  mSse42HvLogoJpeg[SSE42HV_LOGO_JPEG_BYTES];

#endif // SSE42HV_LOGO_JPEG_H_
