/** @file
  Type vocabulary for the VT-x auto-enable modules (hw/bios/vtx_*).

  This is the same idiom hw/fonts/gfxdecode uses: the firmware build includes
  <Uefi.h>; a host build gets the EDK II names from the standard integer types.
  Nothing here depends on libc.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef VTX_TYPES_H_
#define VTX_TYPES_H_

#if defined (VTX_HOST_BUILD)
#include <stdint.h>
#include <stddef.h>

typedef uint8_t   UINT8;
typedef uint16_t  UINT16;
typedef uint32_t  UINT32;
typedef uint64_t  UINT64;
typedef int32_t   INT32;
typedef size_t    UINTN;
typedef int       BOOLEAN;
typedef char      CHAR8;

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

#ifndef IN
#define IN
#endif
#ifndef OUT
#define OUT
#endif
#ifndef OPTIONAL
#define OPTIONAL
#endif

#else
#include <Uefi.h>
#endif

#endif // VTX_TYPES_H_
