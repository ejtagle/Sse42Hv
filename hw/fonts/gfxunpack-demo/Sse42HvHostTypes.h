/** @file
  Minimal type vocabulary so the firmware's GfxPack decoder can be built on a
  host compiler with no EDK II tree and no libc dependency of its own.

  This header is ONLY used by the host tools in hw/fonts/demo; the firmware
  build includes <Uefi.h> instead and never sees these definitions.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef SSE42HV_HOST_TYPES_H_
#define SSE42HV_HOST_TYPES_H_

#include <stdint.h>
#include <stddef.h>

typedef uint8_t   UINT8;
typedef uint16_t  UINT16;
typedef uint32_t  UINT32;
typedef uint64_t  UINT64;
typedef int8_t    INT8;
typedef int16_t   INT16;
typedef int32_t   INT32;
typedef int64_t   INT64;
typedef size_t    UINTN;
typedef intptr_t  INTN;
typedef int       BOOLEAN;

#ifndef TRUE
#define TRUE   1
#define FALSE  0
#endif

#ifndef NULL
#define NULL   ((void *)0)
#endif

#ifndef CONST
#define CONST  const
#endif

#ifndef STATIC
#define STATIC static
#endif

#ifndef VOID
#define VOID   void
#endif

//
// EDK II parameter-direction markers.  Base.h defines them empty, so the
// firmware source reads the same on both sides of the host boundary.
//
#define IN
#define OUT
#define OPTIONAL


#endif // SSE42HV_HOST_TYPES_H_
