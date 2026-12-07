/** @file
  gfxunpack-demo - reference decoder and round-trip verifier for the GfxPack
  compressed bitmap format.

  It decodes a packed blob with the SAME C decoder the boot manager links
  (hw/fonts/gfxdecode/gfxdecode.c, compiled here with GFX_HOST_BUILD), and it
  can write the result as a BMP so a human can look at it.

  Two jobs:
    * dump-font   - decode a packed font and write one text line per glyph
                    (advance, bounding box, offsets, bitmap bytes) plus the
                    whole-face hash the firmware's runtime KAT compares
                    against.  tools/fonts/verify_roundtrip.py diffs this
                    against the glyphs parsed out of the original .fon/.h
                    sources, so the check is encoder -> decoder, not
                    decoder -> decoder.
    * render-sheet- draw every glyph of the face into a BMP contact sheet.

  Usage:
    gfxunpack-demo dump-font    <blob.h> <out.txt>
    gfxunpack-demo render-sheet <blob.h> <out.bmp> [columns]

  The blob is read from a C header (the committed hw/fonts/data headers), so the
  verifier consumes exactly the bytes the firmware is built from.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gfxdecode.h"

/**
  Read the byte values of a C array initialiser.  Accepts the files gfxpack
  emits: "static const unsigned char name[] PROGMEM = { 0x00, ... };".
**/
static unsigned char *
ReadBlob (
  const char  *Path,
  size_t      *Size
  )
{
  FILE          *File;
  long           Length;
  char          *Text;
  unsigned char *Blob;
  size_t         Count;
  size_t         Capacity;
  char          *Cursor;

  File = fopen (Path, "rb");
  if (File == NULL) {
    fprintf (stderr, "gfxunpack-demo: cannot open %s\n", Path);
    return NULL;
  }

  fseek (File, 0, SEEK_END);
  Length = ftell (File);
  fseek (File, 0, SEEK_SET);
  if (Length <= 0) {
    fclose (File);
    return NULL;
  }

  Text = malloc ((size_t)Length + 1);
  if (Text == NULL) {
    fclose (File);
    return NULL;
  }

  if (fread (Text, 1, (size_t)Length, File) != (size_t)Length) {
    free (Text);
    fclose (File);
    return NULL;
  }

  Text[Length] = '\0';
  fclose (File);

  Capacity = (size_t)Length / 4 + 16;
  Blob     = malloc (Capacity);
  if (Blob == NULL) {
    free (Text);
    return NULL;
  }

  Count  = 0;
  Cursor = strchr (Text, '{');
  if (Cursor == NULL) {
    free (Text);
    free (Blob);
    return NULL;
  }

  Cursor++;
  while (*Cursor != '\0' && *Cursor != '}') {
    while ((*Cursor == ' ') || (*Cursor == '\t') || (*Cursor == '\r') ||
           (*Cursor == '\n') || (*Cursor == ',')) {
      Cursor++;
    }

    if ((*Cursor == '}') || (*Cursor == '\0')) {
      break;
    }

    if ((Cursor[0] == '0') && ((Cursor[1] == 'x') || (Cursor[1] == 'X'))) {
      char *End;
      unsigned long Value;

      Value = strtoul (Cursor, &End, 16);
      if (End == Cursor) {
        break;
      }

      Cursor = End;
      if (Count == Capacity) {
        break;
      }

      Blob[Count++] = (unsigned char)Value;
    } else if ((*Cursor >= '0') && (*Cursor <= '9')) {
      char *End;
      unsigned long Value;

      Value = strtoul (Cursor, &End, 10);
      if (End == Cursor) {
        break;
      }

      Cursor = End;
      if (Count == Capacity) {
        break;
      }

      Blob[Count++] = (unsigned char)Value;
    } else {
      Cursor++;
    }
  }

  free (Text);
  *Size = Count;
  return Blob;
}

static int
DumpFont (
  const char            *BlobPath,
  const char            *OutPath,
  const unsigned char   *Blob,
  size_t                 Size
  )
{
  GFX_FONT  Font;
  GFX_GLYPH Glyph;
  FILE      *Out;
  unsigned   Ch;
  unsigned   Index;
  unsigned   Glyphs;

  (void)BlobPath;

  if (!GfxFontParse (&Font, Blob, (UINT32)Size)) {
    fprintf (stderr, "gfxunpack-demo: %s is not a decodable GfxPack font\n", BlobPath);
    return 1;
  }

  Out = fopen (OutPath, "wb");
  if (Out == NULL) {
    fprintf (stderr, "gfxunpack-demo: cannot write %s\n", OutPath);
    return 1;
  }

  fprintf (Out, "# gfxdecode font dump v1\n");
  fprintf (
    Out,
    "font height=%u ascent=%u first=%u last=%u prop=%u fixed=%u hash=%08x\n",
    (unsigned)Font.Height,
    (unsigned)Font.Ascent,
    (unsigned)Font.FirstChar,
    (unsigned)Font.LastChar,
    (unsigned)(Font.Proportional ? 1 : 0),
    (unsigned)Font.FixedAdvance,
    (unsigned)GfxFontHash (&Font, 2166136261u)
    );

  Glyphs = 0;
  for (Ch = Font.FirstChar; Ch <= Font.LastChar; Ch++) {
    if (!GfxFontGlyph (&Font, (UINT8)Ch, &Glyph)) {
      fprintf (Out, "glyph %u FAILED\n", Ch);
      continue;
    }

    fprintf (
      Out,
      "glyph %u adv=%u w=%u h=%u ox=%u oy=%u bits=",
      Ch,
      (unsigned)Glyph.Advance,
      (unsigned)Glyph.Width,
      (unsigned)Glyph.Height,
      (unsigned)Glyph.OffsetX,
      (unsigned)Glyph.OffsetY
      );

    for (Index = 0; Index < ((Glyph.Width + 7u) / 8u) * Glyph.Height; Index++) {
      fprintf (Out, "%02x", Glyph.Bits[Index]);
    }

    fprintf (Out, "\n");
    Glyphs++;
  }

  fprintf (Out, "# glyphs=%u\n", Glyphs);
  fclose (Out);
  printf ("decoded %u glyphs\n", Glyphs);
  return 0;
}

static void
PutPixel (
  unsigned char  *Pixels,
  unsigned        Width,
  unsigned        X,
  unsigned        Y,
  unsigned char  R,
  unsigned char  G,
  unsigned char  B
  )
{
  unsigned char *P;

  P    = Pixels + (Y * Width + X) * 3u;
  P[0] = B;
  P[1] = G;
  P[2] = R;
}

static int
WriteBmp (
  const char           *Path,
  unsigned              Width,
  unsigned              Height,
  const unsigned char  *Pixels
  )
{
  FILE           *File;
  unsigned char   Header[54];
  unsigned        RowSize;
  unsigned        Y;

  File = fopen (Path, "wb");
  if (File == NULL) {
    return 1;
  }

  RowSize = (Width * 3u + 3u) & ~3u;
  memset (Header, 0, sizeof (Header));
  Header[0]  = 'B';
  Header[1]  = 'M';
  Header[2]  = (unsigned char)((54 + RowSize * Height) & 0xFF);
  Header[3]  = (unsigned char)(((54 + RowSize * Height) >> 8) & 0xFF);
  Header[4]  = (unsigned char)(((54 + RowSize * Height) >> 16) & 0xFF);
  Header[5]  = (unsigned char)(((54 + RowSize * Height) >> 24) & 0xFF);
  Header[10] = 54;
  Header[14] = 40;
  Header[18] = (unsigned char)(Width & 0xFF);
  Header[19] = (unsigned char)((Width >> 8) & 0xFF);
  Header[22] = (unsigned char)(Height & 0xFF);
  Header[23] = (unsigned char)((Height >> 8) & 0xFF);
  Header[26] = 1;
  Header[28] = 24;
  fwrite (Header, 1, sizeof (Header), File);

  for (Y = Height; Y > 0; Y--) {
    const unsigned char *Row;
    unsigned             X;
    unsigned char        Pad[3] = { 0, 0, 0 };

    Row = Pixels + (size_t)(Y - 1) * Width * 3u;
    fwrite (Row, 1, (size_t)Width * 3u, File);
    for (X = (unsigned)(Width * 3u); X < RowSize; X++) {
      fwrite (Pad, 1, 1, File);
    }
  }

  fclose (File);
  return 0;
}

static int
RenderSheet (
  const char           *BlobPath,
  const char           *OutPath,
  const unsigned char  *Blob,
  size_t                Size,
  unsigned              Columns
  )
{
  GFX_FONT       Font;
  GFX_GLYPH      Glyph;
  unsigned char  *Pixels;
  unsigned        CellW;
  unsigned        CellH;
  unsigned        Rows;
  unsigned        Width;
  unsigned        Height;
  unsigned       *Advances;
  unsigned        Ch;
  unsigned        Index;
  unsigned        X;
  unsigned        Y;

  if (!GfxFontParse (&Font, Blob, (UINT32)Size)) {
    fprintf (stderr, "gfxunpack-demo: %s is not a decodable GfxPack font\n", BlobPath);
    return 1;
  }

  CellW  = (unsigned)Font.Height + 2u;
  CellH  = (unsigned)Font.Height + 2u;
  Rows   = ((unsigned)(Font.LastChar - Font.FirstChar) + Columns) / Columns;
  Width  = Columns * CellW;
  Height = Rows * CellH;

  Pixels = malloc ((size_t)Width * Height * 3u);
  if (Pixels == NULL) {
    return 1;
  }

  memset (Pixels, 0, (size_t)Width * Height * 3u);

  for (Ch = Font.FirstChar; Ch <= Font.LastChar; Ch++) {
    unsigned Slot;

    Slot = Ch - Font.FirstChar;
    if (!GfxFontGlyph (&Font, (UINT8)Ch, &Glyph)) {
      continue;
    }

    X = (Slot % Columns) * CellW;
    Y = (Slot / Columns) * CellH;

    for (Index = 0; Index < (unsigned)Glyph.Height; Index++) {
      unsigned Bit;

      for (Bit = 0; Bit < (unsigned)Glyph.Width; Bit++) {
        if (!GfxFontPixel (&Glyph, Bit, Index)) {
          continue;
        }

        PutPixel (Pixels, Width,
                  X + Glyph.OffsetX + Bit,
                  Y + (unsigned)Font.Ascent - (unsigned)Font.Ascent + (unsigned)Glyph.OffsetY + Index,
                  0xFF, 0xFF, 0xFF);
      }
    }
  }

  (void)Advances;
  (void)WriteBmp (OutPath, Width, Height, Pixels);
  free (Pixels);
  printf ("sheet %ux%u written\n", Width, Height);
  return 0;
}

int
main (
  int          argc,
  const char  *argv[]
  )
{
  unsigned char *Blob;
  size_t         Size;
  int            Status;

  if (argc < 4) {
    fprintf (
      stderr,
      "usage: %s dump-font    <blob.h> <out.txt>\n"
      "       %s render-sheet <blob.h> <out.bmp> [columns]\n",
      argv[0], argv[0]
      );
    return 2;
  }

  Blob = ReadBlob (argv[2], &Size);
  if ((Blob == NULL) || (Size == 0)) {
    fprintf (stderr, "gfxunpack-demo: cannot parse %s\n", argv[2]);
    return 1;
  }

  printf ("blob %s: %u bytes\n", argv[2], (unsigned)Size);

  if (strcmp (argv[1], "dump-font") == 0) {
    Status = DumpFont (argv[2], argv[3], Blob, Size);
  } else if (strcmp (argv[1], "render-sheet") == 0) {
    unsigned Columns = 16;

    if (argc > 4) {
      Columns = (unsigned)strtoul (argv[4], NULL, 10);
      if (Columns == 0) {
        Columns = 16;
      }
    }

    Status = RenderSheet (argv[2], argv[3], Blob, Size, Columns);
  } else {
    fprintf (stderr, "gfxunpack-demo: unknown command %s\n", argv[1]);
    Status = 2;
  }

  free (Blob);
  return Status;
}
