/** @file
  Size and symbol of the boot manager's JPEG logo.  See Sse42HvLogoJpeg.c.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef SSE42HV_LOGO_JPEG_H_
#define SSE42HV_LOGO_JPEG_H_

#include <Uefi.h>

//
// The source and the destination are square, and the renderer
// (Sse42HvBootGfxDrawLogo) scales both axes by the same Size argument, so the
// emblem goes to the screen 1:1 in aspect: no independent X/Y scaling.  A
// non-square pair here would let a future edit squash it again; keep them
// equal.
//
#define SSE42HV_LOGO_JPEG_WIDTH   256u
#define SSE42HV_LOGO_JPEG_HEIGHT  256u
#define SSE42HV_LOGO_JPEG_BYTES   25732u

#if SSE42HV_LOGO_JPEG_WIDTH != SSE42HV_LOGO_JPEG_HEIGHT
#error "the logo JPEG must be square (see tools/mk_logo.py)"
#endif

extern CONST UINT8  mSse42HvLogoJpeg[SSE42HV_LOGO_JPEG_BYTES];

#endif // SSE42HV_LOGO_JPEG_H_
