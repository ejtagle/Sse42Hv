@echo off
rem Build the GfxPack packer's font path with MSVC.
rem
rem   build-msvc.bat [output.exe]
rem
rem Produces a console tool that packs a .fon or a u8glib .h font into the
rem GfxPack .h blob.  No FreeType is needed: gfxpack_stubs.cpp stands in for
rem the .ttf/.woff importers, which this tree does not use.
rem
rem For the full front end (colour and alpha images, FreeType input) the
rem author's gfx_import.cpp can be linked instead:
rem
rem   cl /nologo /EHsc /utf-8 /O2 gfx_import.cpp CompressFont.cpp
rem      CompressMonoBitmap.cpp CompressMonoImage.cpp CompressColorImage.cpp
rem      CompressAlphaImage.cpp ImportFNT.cpp ImportU8GFNT.cpp ImportBDF.cpp
rem      ByteStream.cpp MonochromeImage.cpp ColorImage.cpp AlphaImage.cpp
rem      PixelArea.cpp Stream.cpp gfxpack_stubs.cpp
rem
rem (That path needs <intrin.h>, so MSVC only.)
setlocal
set OUT=%~1
if "%OUT%"=="" set OUT=..\..\..\tmp\gfxpack.exe

where cl >nul 2>nul
if errorlevel 1 (
    echo gfxpack: cl.exe is not on PATH; run this from a Developer Command Prompt.
    exit /b 1
)

cl /nologo /EHsc /utf-8 /W3 /O2 /Fe:%OUT% ^
   gfxpack_cli.cpp gfxpack_stubs.cpp CompressFont.cpp CompressMonoImage.cpp ^
   CompressMonoBitmap.cpp ImportFNT.cpp ImportU8GFNT.cpp ImportBDF.cpp ^
   ByteStream.cpp MonochromeImage.cpp PixelArea.cpp
if errorlevel 1 exit /b 1
echo gfxpack: %OUT%
