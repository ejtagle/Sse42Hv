/** @file
  Boot manager text content and word wrapping.  See Sse42HvBootText.h.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include "Sse42HvBootText.h"
#include "Sse42HvVersion.h"

//
// The [S] page is the board's text-only identity proof: the version line must
// fit the 80-byte line buffer (79 visible columns plus the terminator) before
// the code below can silently truncate it.  This is a build-time assertion,
// not a comment; see the failed-build counterfactual in the task report.
//
STATIC_ASSERT (
  sizeof (SSE42HV_BOOT_VERSION_LINE) <= SSE42HV_BOOT_TEXT_LINE_MAX,
  "SSE42HV_BOOT_VERSION_LINE must fit the support page's line buffer"
  );

STATIC
UINTN
BootTextStrLen (
  IN CONST CHAR8  *Text
  )
{
  UINTN  Length;

  if (Text == NULL) {
    return 0;
  }
  for (Length = 0; Text[Length] != '\0'; Length++) {
  }
  return Length;
}

STATIC
VOID
BootTextCopy (
  IN OUT CHAR8        *Destination,
  IN UINTN            DestinationMax,
  IN CONST CHAR8      *Source
  )
{
  UINTN  Index;

  if ((Destination == NULL) || (DestinationMax == 0)) {
    return;
  }
  for (Index = 0; (Index + 1 < DestinationMax) && (Source != NULL) &&
                  (Source[Index] != '\0'); Index++) {
    Destination[Index] = Source[Index];
  }
  Destination[Index] = '\0';
}

VOID
Sse42HvBootTextAdd (
  IN OUT SSE42HV_BOOT_TEXT  *Text,
  IN CONST CHAR8            *Line
  )
{
  if ((Text == NULL) || (Text->Count >= SSE42HV_BOOT_TEXT_MAX_LINES)) {
    return;
  }
  BootTextCopy (Text->Lines[Text->Count], SSE42HV_BOOT_TEXT_LINE_MAX, Line);
  Text->Count++;
}

VOID
Sse42HvBootTextBlank (
  IN OUT SSE42HV_BOOT_TEXT  *Text
  )
{
  Sse42HvBootTextAdd (Text, "");
}

VOID
Sse42HvBootTextWrap (
  IN OUT SSE42HV_BOOT_TEXT  *Text,
  IN CONST CHAR8            *Source,
  IN UINTN                  Cols,
  IN CONST CHAR8            *FirstPrefix,
  IN CONST CHAR8            *Hanging
  )
{
  CHAR8  Line[SSE42HV_BOOT_TEXT_LINE_MAX];
  UINTN  Length;
  UINTN  Index;
  UINTN  WordStart;
  UINTN  WordLength;

  if ((Text == NULL) || (Source == NULL)) {
    return;
  }
  if (Cols >= SSE42HV_BOOT_TEXT_LINE_MAX) {
    Cols = SSE42HV_BOOT_TEXT_LINE_MAX - 1;
  }
  if (Cols < 12) {
    Cols = 12;
  }

  Line[0] = '\0';
  Length  = 0;

  //
  // The first prefix is part of line 0.  Continuation lines get Hanging (the
  // bullet indent) instead.
  //
  BootTextCopy (Line, sizeof (Line), FirstPrefix);
  Length = BootTextStrLen (Line);

  Index = 0;
  while (Source[Index] != '\0') {
    while (Source[Index] == ' ') {
      Index++;
    }
    if (Source[Index] == '\0') {
      break;
    }

    WordStart = Index;
    while ((Source[Index] != '\0') && (Source[Index] != ' ')) {
      Index++;
    }
    WordLength = Index - WordStart;

    //
    // Flush BEFORE writing the word when it cannot fit, never inside it:
    // dropping the tail of a word is how "my" became "m" on the previous
    // capture.  A word longer than a whole line is the only case that is
    // clipped, and none of the shipped text has one.
    //
    if ((Length > 0) && (Length + 1 + WordLength > Cols)) {
      Sse42HvBootTextAdd (Text, Line);
      BootTextCopy (Line, sizeof (Line), Hanging);
      Length = BootTextStrLen (Line);
    }

    if ((Length > 0) && (Length < Cols)) {
      Line[Length++] = ' ';
      Line[Length]   = '\0';
    }

    while ((WordLength > 0) && (Length + 1 < SSE42HV_BOOT_TEXT_LINE_MAX)) {
      Line[Length++] = Source[WordStart++];
      WordLength--;
    }
    Line[Length] = '\0';
  }

  if (Length > 0) {
    Sse42HvBootTextAdd (Text, Line);
  }
}

VOID
Sse42HvBootTextBuildSupport (
  IN OUT SSE42HV_BOOT_TEXT  *Text,
  IN UINTN                  Cols,
  IN BOOLEAN                IncludeTitle
  )
{
  if (Text == NULL) {
    return;
  }
  Text->Count = 0;

  if (IncludeTitle) {
    Sse42HvBootTextAdd (Text, SSE42HV_BOOT_SUPPORT_TITLE);
    Sse42HvBootTextAdd (Text, "==============================================================================");
    Sse42HvBootTextBlank (Text);
  }

  //
  // The release identity, on the first page and in both renderers: the 80x25
  // support page previously carried no version at all, so a text-only board
  // with no serial capture could not confirm which build it was running.
  //
  Sse42HvBootTextAdd (Text, SSE42HV_BOOT_VERSION_LINE);
  Sse42HvBootTextBlank (Text);

  Sse42HvBootTextWrap (Text, SSE42HV_BOOT_SUPPORT_INTRO1, Cols, NULL, NULL);
  Sse42HvBootTextBlank (Text);
  Sse42HvBootTextWrap (Text, SSE42HV_BOOT_SUPPORT_INTRO2, Cols, NULL, NULL);
  Sse42HvBootTextBlank (Text);
  Sse42HvBootTextWrap (Text, SSE42HV_BOOT_SUPPORT_KOFI, Cols, NULL, NULL);
  Sse42HvBootTextAdd (Text, SSE42HV_BOOT_SUPPORT_URL);
  Sse42HvBootTextBlank (Text);
  Sse42HvBootTextAdd (Text, SSE42HV_BOOT_SUPPORT_DONATIONS);
  Sse42HvBootTextBlank (Text);
  Sse42HvBootTextWrap (Text, SSE42HV_BOOT_SUPPORT_HW, Cols, "  * ", "    ");
  Sse42HvBootTextWrap (Text, SSE42HV_BOOT_SUPPORT_TIME, Cols, "  * ", "    ");
  Sse42HvBootTextBlank (Text);
  Sse42HvBootTextAdd (Text, SSE42HV_COPYRIGHT_LINE);
  Sse42HvBootTextAdd (Text, SSE42HV_BOOT_SUPPORT_THANKS);
}
