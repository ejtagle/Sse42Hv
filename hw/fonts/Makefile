# GNU Makefile for the GfxPack host tools.
#
#   make                     - build gfxpack (the packer) and gfxunpack-demo
#                              (the host reference decoder)
#   make roundtrip           - build, then run the full font round trip:
#                              re-pack every face (the four supplied sources and
#                              the two BDF faces), require the blobs to be
#                              byte-identical to the committed ones, decode
#                              them with the firmware's decoder and require
#                              every glyph to be pixel-identical to the source
#   make layout-test         - the proportional-layout unit test: the body
#                              face's width("iiii") must be < width("WWWW")
#   make logo-test           - the logo-aspect test (needs Pillow): the
#                              committed JPEG's emblem must be circular
#   make test                - roundtrip + layout-test
#   make blobs               - regenerate hw/fonts/data from the supplied fonts
#   make freetype-atlas      - OPT-IN: build the FreeType 2.9 font importer
#                              (needs FREETYPE_SRC=<extracted freetype-2.9>)
#   make clean               - remove what this Makefile built
#
# Nothing here is needed to build the firmware: it consumes the committed
# blobs in hw/fonts/data and the committed decoder in hw/fonts/gfxdecode.
# This Makefile exists so a maintainer on Linux or macOS can (a) rebuild the
# blobs from the supplied sources and (b) prove the encoder, the committed
# blobs and the firmware decoder still agree.
#
# Windows equivalents, compiling the SAME sources with MSVC:
#   hw/fonts/gfxpack/build-msvc.bat
#   hw/fonts/gfxunpack-demo/build-msvc.bat
# Neither build is authoritative over the other: `make roundtrip` requires the
# blobs to be byte-identical, so a divergence between compilers fails it.
#
# SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
# SPDX-License-Identifier: BSD-2-Clause-Patent

CC       ?= cc
CXX      ?= c++
PYTHON   ?= python3
CFLAGS   ?= -O2 -Wall -Wextra -std=c99
CXXFLAGS ?= -O2 -Wall -Wextra -std=c++11

BUILD      := build
PACKER     := $(BUILD)/gfxpack
DEMO       := $(BUILD)/gfxunpack-demo
DECODER    := gfxdecode/gfxdecode.c
DECODER_H  := gfxdecode/gfxdecode.h
PY         := ../../tools/fonts/gfxpack.py

PACKER_SRCS := \
	gfxpack/gfxpack_cli.cpp \
	gfxpack/gfxpack_stubs.cpp \
	gfxpack/CompressFont.cpp \
	gfxpack/CompressMonoImage.cpp \
	gfxpack/CompressMonoBitmap.cpp \
	gfxpack/ImportFNT.cpp \
	gfxpack/ImportU8GFNT.cpp \
	gfxpack/ImportBDF.cpp \
	gfxpack/ByteStream.cpp \
	gfxpack/MonochromeImage.cpp \
	gfxpack/PixelArea.cpp

.PHONY: all roundtrip test layout-test logo-test blobs clean freetype-atlas

all: $(PACKER) $(DEMO)

$(BUILD):
	@mkdir -p $(BUILD)

$(PACKER): $(PACKER_SRCS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -Igfxpack -o $@ $(PACKER_SRCS)

$(DEMO): gfxunpack-demo/gfxunpack-demo.c $(DECODER) $(DECODER_H) | $(BUILD)
	$(CC) $(CFLAGS) -DGFX_HOST_BUILD -Igfxdecode -Igfxunpack-demo -o $@ \
	    gfxunpack-demo/gfxunpack-demo.c $(DECODER)

# Rebuild the committed headers from the supplied sources.  Not part of `all`:
# a normal build must not rewrite committed data by accident.
blobs: $(PACKER)
	$(PYTHON) $(PY) import --packer $(PACKER) \
	    --sources gfxpack/fonts --out data --workdir $(BUILD)/pack

roundtrip: all
	$(PYTHON) $(PY) verify --packer $(PACKER) --demo $(DEMO) \
	    --sources gfxpack/fonts --data data --workdir $(BUILD)/pack

# The layout rule lives in the firmware's decoder (GfxFontAdvancePixels) and its
# consumer (Sse42HvBootGfx.c); this test reads the committed blobs with the
# independent Python reader, applies the same rule and requires
# width("iiii") < width("WWWW") for the face the boot menu selects.
layout-test:
	$(PYTHON) ../../tools/fonts/test_layout.py

# Needs Pillow (the workspace Python has it): decodes the committed JPEG.
logo-test:
	$(PYTHON) ../../tools/test_logo_aspect.py

test: roundtrip layout-test

#
# OPT-IN FreeType importer (ImportFreeType.cpp / ImportAntialiasedFreeType.cpp).
# It needs FreeType 2.9 exactly - the version it was written against - and is a
# development-time tool only: it is not part of the firmware and not part of the
# default build.  Point FREETYPE_SRC at an extracted freetype-2.9 tree:
#
#   make freetype-atlas FREETYPE_SRC=/path/to/freetype-2.9
#
# FreeType is dual-licensed (FTL or GPLv2); this target uses it under the
# FreeType Project License, whose attribution is in docs/fonts/README.md and
# NOTICE.  The library is NOT vendored here and is not relicensed.
#
freetype-atlas:
	@if [ -z "$(FREETYPE_SRC)" ]; then \
	    echo "freetype-atlas: set FREETYPE_SRC to an extracted freetype-2.9 tree."; \
	    echo "  The importer was written against FreeType 2.9; see docs/fonts/README.md section 5."; \
	    exit 2; \
	fi
	@if [ ! -f "$(FREETYPE_SRC)/include/ft2build.h" ]; then \
	    echo "freetype-atlas: $(FREETYPE_SRC) does not look like a freetype-2.9 source tree."; \
	    exit 2; \
	fi
	$(CXX) $(CXXFLAGS) -I$(FREETYPE_SRC)/include -Igfxpack \
	    -o $(BUILD)/gfxpack-freetype \
	    gfxpack/gfx_import.cpp \
	    gfxpack/CompressFont.cpp gfxpack/CompressMonoImage.cpp \
	    gfxpack/CompressMonoBitmap.cpp gfxpack/CompressColorImage.cpp \
	    gfxpack/CompressAlphaImage.cpp gfxpack/ImportFNT.cpp \
	    gfxpack/ImportU8GFNT.cpp gfxpack/ImportBDF.cpp gfxpack/ImportFreeType.cpp \
	    gfxpack/ImportAntialiasedFreeType.cpp gfxpack/ByteStream.cpp \
	    gfxpack/MonochromeImage.cpp gfxpack/ColorImage.cpp \
	    gfxpack/AlphaImage.cpp gfxpack/PixelArea.cpp gfxpack/Stream.cpp \
	    -L$(FREETYPE_SRC)/objs/.libs -lfreetype
	@echo "freetype-atlas: $(BUILD)/gfxpack-freetype (use -x for antialiased output)"

clean:
	rm -rf $(BUILD)
