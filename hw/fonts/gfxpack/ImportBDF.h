#pragma once

#include "ByteStream.h"
#include "CompressMonoImage.h"
#include "Point.h"

/**
  Import a BDF 2.1 bitmap font (Adobe Glyph Bitmap Distribution Format).

  BDF is plain text, so this is a parser, not a rasteriser: no FreeType, no
  antialiasing.  Unlike a .FON, a BDF really carries a per-glyph DWIDTH, so the
  emitted face is always tagged proportional (flags bit 6) and the stored byte
  is the source's advance, not a nominal cell.

  Fields read: STARTFONT, FONTBOUNDINGBOX, FONT_ASCENT, FONT_DESCENT, CHARS and,
  per glyph, ENCODING / DWIDTH / BBX / BITMAP / ENDCHAR.  Only the character
  range requested by the caller is packed (default 32..126, printable ASCII),
  and every code in that range must exist in the file.

  The blob format is unchanged: this importer produces the same container the
  .FON, u8glib and FreeType importers do (see docs/FORMAT_gfxpack.md).

  @param[in]  order            Pixel scan order (VRUDLR0 is what the firmware reads).
  @param[in]  bdffile          Source .bdf path.
  @param[out] fontSize         FONTBOUNDINGBOX width and the packed cell height.
  @param[out] usedSpace        Uncompressed source bitmap bytes (for the dump comment).
  @param[in]  forcedStartCode  First character code, or -1 for 32.
  @param[in]  forcedEndCode    Last character code, or -1 for 126.

  @return The packed font blob.

  @throws const char* on a malformed or unsupported file.
**/
ByteStream importBDF(PixelScanOrder order, const char* bdffile, Point& fontSize,
                     int& usedSpace,
                     int forcedStartCode, int forcedEndCode);
