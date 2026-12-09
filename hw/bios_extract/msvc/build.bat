@echo off
rem Build the hw/bios_extract fork with MSVC.
rem
rem Upstream src/*.c are POSIX (mmap, le16toh, memmem); shim\ supplies those on
rem Win32 and the upstream sources are compiled unmodified.  /Zp1 reproduces
rem the Makefile's -fpack-struct, which the AMI95 part header layout needs; it
rem is applied to the upstream sources only, because packing the Windows SDK
rem headers breaks winnt.h (the shim needs no packing).
rem
rem See ..\README.md section 4.2.  Set VCVARS to override the toolchain.
setlocal
cd /d "%~dp0"

if defined VCVARS goto have_vcvars
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto default_vcvars
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
if defined VCVARS goto have_vcvars
:default_vcvars
set "VCVARS=%ProgramFiles%\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat"
:have_vcvars
if not exist "%VCVARS%" (
  echo Error: vcvars64.bat not found; set VCVARS to its path. 1>&2
  exit /b 1
)
echo Toolchain: %VCVARS%
call "%VCVARS%" >nul || exit /b 1

if exist obj rmdir /s /q obj
mkdir obj || exit /b 1

cl /nologo /c /Zp1 /O2 /W3 /D_CRT_SECURE_NO_WARNINGS /I shim /I ..\src "/FI%~dp0shim\prelude.h" ^
   ..\src\bios_extract.c ..\src\ami.c ..\src\award.c ..\src\phoenix.c ^
   ..\src\lh5_extract.c ..\src\compat.c /Fo:obj\ || exit /b 1
cl /nologo /c /O2 /W3 /D_CRT_SECURE_NO_WARNINGS /I shim "/FI%~dp0shim\prelude.h" ^
   shim\winposix.c /Fo:obj\ || exit /b 1
cl /nologo /c /O2 /W3 /D_CRT_SECURE_NO_WARNINGS shim\runner.c /Fo:obj\ || exit /b 1
link /nologo /OUT:bios_extract.exe obj\*.obj || exit /b 1
echo BUILD OK: %~dp0bios_extract.exe
