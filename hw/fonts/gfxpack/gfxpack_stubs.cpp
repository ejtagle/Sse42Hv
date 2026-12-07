// Host-build shim for the GfxPack packer.
//
// The two FreeType-backed importers are only reachable for .ttf/.woff inputs.
// The monochrome paths used by Sse42Hv (a Windows .fon and a u8glib .h font)
// never call them, so this shim lets the *unmodified* encoder be built without
// a FreeType SDK: a FreeType input fails loudly instead of being mis-decoded.
//
// It is part of the build harness, not of the author's tool.
//
// SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
// SPDX-License-Identifier: BSD-2-Clause-Patent

#include "ImportFreeType.h"
#include "ImportAntialiasedFreeType.h"

ByteStream importFreeType(PixelScanOrder, const char*, bool, Point&, int&, int, int, int)
{
	throw "importFreeType: this build has no FreeType; supply only .fon/.h fonts";
}

ByteStream importAntialiasedFreeType(const char*, bool, Point&, int&, int, int, int)
{
	throw "importAntialiasedFreeType: this build has no FreeType; supply only .fon/.h fonts";
}
