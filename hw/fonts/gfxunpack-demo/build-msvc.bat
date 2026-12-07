@echo off
rem Build gfxunpack-demo (and, on the same command line, the firmware's own
rem decoder) with MSVC.
rem
rem   build-msvc.bat [output.exe]
rem
rem The decoder source is hw/fonts/gfxdecode/gfxdecode.c - the same file the
rem boot manager links.  GFX_HOST_BUILD only swaps <Uefi.h> for the host type
rem vocabulary; no source fork, no second implementation.
setlocal
set OUT=%~1
if "%OUT%"=="" set OUT=gfxunpack-demo.exe

where cl >nul 2>nul
if errorlevel 1 (
    echo gfxunpack-demo: cl.exe is not on PATH; run this from a Developer Command Prompt.
    exit /b 1
)

cl /nologo /W4 /O2 /DGFX_HOST_BUILD /I. /I..\gfxdecode /Fe:%OUT% ^
   gfxunpack-demo.c ..\gfxdecode\gfxdecode.c
if errorlevel 1 exit /b 1
echo gfxunpack-demo: %OUT%
