@echo off
@REM Build only the new CSM legacy block I/O module (DuetPkg/BiosBlockIoDxe).
@REM Assumes the rest of the RELEASE tree is already built (build_duet_rel.cmd).
setlocal
set WORKSPACE=C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\duet\edk2-201808
set EDK_TOOLS_PATH=%WORKSPACE%\BaseTools
set EDK_TOOLS_BIN=C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\duet\bt32
set PATH=C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\tools\nasm-3.02;%EDK_TOOLS_BIN%;%PATH%
set TMP=C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\duet\tmp
set TEMP=%TMP%
set CL=
set _CL_=
set VS2015_PREFIX=C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\duet\vsroot\
call "C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools\VC\Auxiliary\Build\vcvarsall.bat" x86_amd64
if errorlevel 1 exit /b 91
cd /d %WORKSPACE%
echo CSM_BUILD_START %DATE% %TIME%
build -p DuetPkg\DuetPkgX64.dsc -a X64 -t VS2015x86 -b RELEASE -n 4 -m DuetPkg\BiosBlockIoDxe\BiosBlockIoDxe.inf
echo CSM_BUILD_EXIT=%ERRORLEVEL% %DATE% %TIME%
exit /b %ERRORLEVEL%
