#!/bin/sh
# Build the GfxPack packer's font path with any host C++ compiler.
#
#   ./build-gcc.sh [output]
#
# This is what the CI round-trip job runs: the encoder must build on a plain
# Linux runner with no FreeType and no MSVC-only intrinsics, because the job
# re-packs every supplied face and requires the bytes to match the committed
# blobs exactly.
#
# SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -e
CXX="${CXX:-g++}"
OUT="${1:-gfxpack}"
cd "$(dirname "$0")"
"$CXX" -O2 -std=c++11 -o "$OUT" \
    gfxpack_cli.cpp gfxpack_stubs.cpp CompressFont.cpp CompressMonoImage.cpp \
    CompressMonoBitmap.cpp ImportFNT.cpp ImportU8GFNT.cpp ImportBDF.cpp \
    ByteStream.cpp MonochromeImage.cpp PixelArea.cpp
echo "gfxpack: $OUT"
