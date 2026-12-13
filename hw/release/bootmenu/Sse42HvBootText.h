/** @file
  The boot manager's user-visible text: the splash identity strings and the
  support page, plus the word-wrapper both the graphics and the text-mode
  renderers use.

  This file is the one place the strings live, so the graphical panel and the
  80x25 fallback cannot drift apart.

  ASCII substitutions (the UEFI console is code-page ASCII and the 8x16 font has
  no emoji glyph, so the user's text is adapted, not dropped):
    * the heart emoji is replaced by the "Support the Project" heading over a
      '=' rule line;
    * the coffee-cup emoji is replaced by a '*' bullet marker;
    * the accented 'e' in the copyright holder is transliterated to plain 'e'.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef SSE42HV_BOOT_TEXT_H_
#define SSE42HV_BOOT_TEXT_H_

#include <Uefi.h>

#include "Sse42HvVersion.h"

#define SSE42HV_BOOT_TEXT_MAX_LINES  64
#define SSE42HV_BOOT_TEXT_LINE_MAX   80

//
// The two-line footer of the graphical page.  The copyright is its own line and
// the appeal its own line, because they are centred independently and carry
// different colours (light yellow / light orange).  The URL is the same
// constant the release scripts grep the shipped images for.
//
#define SSE42HV_BOOT_SUPPORT_APPEAL \
  "If this program is useful to you, PLEASE consider supporting us: " \
  SSE42HV_SUPPORT_URL

typedef struct {
  CHAR8   Lines[SSE42HV_BOOT_TEXT_MAX_LINES][SSE42HV_BOOT_TEXT_LINE_MAX];
  UINTN   Count;
} SSE42HV_BOOT_TEXT;

//
// Identity strings (the driver banner uses the same constants from
// Sse42HvVersion.h; only the boot manager's own layout text is here).
//
#define SSE42HV_BOOT_SPLASH_TITLE      "Sse42HvDxe"
#define SSE42HV_BOOT_SPLASH_SUMMARY1   "software-emulated SSE4.2/POPCNT/XSAVE"
#define SSE42HV_BOOT_SPLASH_SUMMARY2   "for Intel Core 2"
#define SSE42HV_BOOT_SPLASH_HINT       "Press S for the support page  -  any key to continue"

//
// The one-line build identity.  The graphics page, the 80x25 menu and the [S]
// support page all compose this same macro (whose commit comes from the
// generated Sse42HvBuildId.h through Sse42HvVersion.h), so a text-only boot
// cannot show a different release identity from the one the graphics page
// shows.  It is deliberately short enough for the 79-column console row and
// the support page's 78-column wrapping; the static asserts in
// Sse42HvBootText.c and Sse42HvBootMenu.c enforce that at build time.
//
#define SSE42HV_BOOT_VERSION_LINE      "Version " SSE42HV_VERSION_STRING

//
// The two words the VT-x toggle offer may use about where the bit came from.
//
// This is the boot menu's half of a contract whose other half is
// hw/bios/vtx_rom_analyse.h: the analyser derives a bit from *this* image's own
// code (provenance "derived"), and only when this image has no VT item at all
// may a later BIOS of the same board supply a bit instead - and then it is
// labelled "inferred_from_revision", with the source image's SHA-256, never
// "derived" (see docs/CMOS_TOGGLE_DESIGN.md section 8).  The driver composes
// the full sentence with VtxProvenanceWording() and publishes it in the refusal
// record's Detail, which this menu prints as-is (Sse42HvRefusal.h); these
// constants are the fixed words the menu itself shows, and they are
// deliberately different so a photograph of the screen cannot confuse the two.
//
#define SSE42HV_BOOT_VTX_DERIVED_WORD   "derived from this ROM"
#define SSE42HV_BOOT_VTX_INFERRED_WORD  "INFERRED from a later BIOS, not this ROM"

//
// Support page.  The wording is the user's, ASCII-adapted (see the file
// comment).  Windows 11 24H2+ is kept exactly as the user wrote it; README
// section 8's verified target says 25H2 - the discrepancy is reported, not
// silently resolved here.
//
#define SSE42HV_BOOT_SUPPORT_TITLE     "Support the Project"
#define SSE42HV_BOOT_SUPPORT_INTRO1    "Bringing clean, unmodified Windows 11 24H2+ support to Intel Core 2 processors takes countless hours of reverse engineering, low-level debugging, and testing across different chipsets."
#define SSE42HV_BOOT_SUPPORT_INTRO2    "If this project saved your old machine from becoming e-waste or helped you in your workflow, please consider supporting my work:"
#define SSE42HV_BOOT_SUPPORT_KOFI      "Buy me a coffee on Ko-fi (one-time tips via PayPal):"
#define SSE42HV_BOOT_SUPPORT_URL       "https://ko-fi.com/ejtagle"
#define SSE42HV_BOOT_SUPPORT_DONATIONS "Where do donations go?"
#define SSE42HV_BOOT_SUPPORT_HW        "Test Hardware: Sourcing specific LGA 775 motherboards, Core 2 Duo/Quad/Extreme CPUs, and legacy chipsets to ensure broad compatibility."
#define SSE42HV_BOOT_SUPPORT_TIME      "Development Time: Maintaining support for upcoming Windows 11 feature updates and new builds."
#define SSE42HV_BOOT_SUPPORT_THANKS    "Thank you!"

/**
  Append one already-fits line.
**/
VOID
Sse42HvBootTextAdd (
  IN OUT SSE42HV_BOOT_TEXT  *Text,
  IN CONST CHAR8            *Line
  );

/**
  Append the empty line used as a paragraph separator.
**/
VOID
Sse42HvBootTextBlank (
  IN OUT SSE42HV_BOOT_TEXT  *Text
  );

/**
  Greedy word wrap.  Every line after the first starts with Hanging (or nothing
  when Hanging is NULL); FirstPrefix is written before the first word, so a
  bullet marker is never lost to the leading-space skip.
**/
VOID
Sse42HvBootTextWrap (
  IN OUT SSE42HV_BOOT_TEXT  *Text,
  IN CONST CHAR8            *Source,
  IN UINTN                  Cols,
  IN CONST CHAR8            *FirstPrefix,
  IN CONST CHAR8            *Hanging
  );

/**
  Build the support page at the given column width.

  @param[in]  IncludeTitle  TRUE for the 80x25 renderer (which draws the title
                            as the first row); FALSE for the graphics renderer
                            (which draws it at its own scale above the body).
**/
VOID
Sse42HvBootTextBuildSupport (
  IN OUT SSE42HV_BOOT_TEXT  *Text,
  IN UINTN                  Cols,
  IN BOOLEAN                IncludeTitle
  );

#endif // SSE42HV_BOOT_TEXT_H_
