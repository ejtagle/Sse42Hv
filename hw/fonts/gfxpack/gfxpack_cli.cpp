// gfxpack_cli - font-only command line for the GfxPack packer.
//
// The author's gfx_import.cpp is the full front end (fonts, colour images,
// alpha images, FreeType input).  This harness is the subset the font round
// trip needs, written so it builds with any host C++ compiler - no FreeType,
// no MSVC intrinsics - because the CI job that re-packs the supplied faces and
// compares the bytes must run on a plain Linux runner.
//
// It adds no compression logic of its own: it calls CompressFont(), i.e. the
// author's encoder, with the same flags the committed blobs were produced
// with.  See docs/fonts/README.md.
//
//   gfxpack_cli <source .fon|.h|.bdf> <out.h> <symbol> [-p] [-f] [-b]
//
//     -p   proportional spacing (per-glyph advance is used by the renderer)
//     -f   the source is a u8glib v1 font header (.h); implied by the suffix,
//          accepted explicitly so a caller can be unambiguous.
//     -b, --bdf
//          the source is an Adobe BDF bitmap font; implied by the .bdf suffix.
//          BDF is parsed directly (no FreeType) and always produces a
//          proportional face: its DWIDTH is a real per-glyph advance.
//
// SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
// SPDX-License-Identifier: BSD-2-Clause-Patent

#include <cstdio>
#include <cstring>

#include "CompressFont.h"
#include "CompressMonoImage.h"

int main(int argc, const char* argv[])
{
	if (argc < 4) {
		std::printf(
			"usage: %s <source .fon|.h|.bdf> <out.h> <symbol> [-p] [-f] [-b]\n"
			"  -p  proportional spacing\n"
			"  -f  source is a u8glib v1 font header\n"
			"  -b, --bdf  source is an Adobe BDF bitmap font\n",
			argv[0]);
		return 2;
	}

	bool proportional = false;
	const char* sourceKind = NULL;
	for (int i = 4; i < argc; i++) {
		if (std::strcmp(argv[i], "-p") == 0) {
			proportional = true;
		} else if (std::strcmp(argv[i], "-f") == 0) {
			// CompressFont() dispatches on the .h suffix; nothing to do.
		} else if ((std::strcmp(argv[i], "-b") == 0) || (std::strcmp(argv[i], "--bdf") == 0)) {
			sourceKind = "bdf";
		} else {
			std::printf("ERROR: unknown flag '%s'\n", argv[i]);
			return 2;
		}
	}

	try {
		// VRUDLR0: vertical stripes, top to bottom, left to right - the scan
		// order the committed faces use (and the only one the firmware decoder
		// implements).
		CompressFont(VRUDLR0, argv[1], argv[2], argv[3], proportional,
		             -1, -1, 10, false, sourceKind);
	} catch (const char* error) {
		std::printf("ERROR: %s\n", error);
		return 1;
	}

	return 0;
}
