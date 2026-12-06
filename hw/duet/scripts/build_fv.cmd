@echo off
@REM Rebuild the DUET firmware volume + loader after `build` has produced all
@REM module .efi files.  `build` always fails at its own GenFds step on this
@REM host (the frozen bt32\GenFds.exe cannot import its own package under the
@REM installed Python), so GenFds is run from the era-correct Python 2.7 with
@REM BaseTools\Source\Python on PYTHONPATH, exactly as the original image was
@REM produced.
setlocal
set ROOT=C:\Users\ejtagle\Documents\deepseek-harness\default-workspace
set WORKSPACE=%ROOT%\work\duet\edk2-201808
set EDK_TOOLS_PATH=%WORKSPACE%\BaseTools
set EDK_TOOLS_BIN=%ROOT%\work\duet\bt32
set PYTHONPATH=%WORKSPACE%\BaseTools\Source\Python
set PATH=%EDK_TOOLS_BIN%;%ROOT%\work\duet\py27;%PATH%
set TMP=%ROOT%\work\duet\tmp
set TEMP=%TMP%
set PYTHONHOME=
cd /d %WORKSPACE%
if errorlevel 1 exit /b 91
echo GENFDS_START %DATE% %TIME%
"%ROOT%\work\duet\py27\python.exe" -m GenFds.GenFds ^
  -f %WORKSPACE%\DuetPkg\DuetPkg.fdf ^
  --conf=%WORKSPACE%\Conf ^
  -o %WORKSPACE%\Build\DuetPkgX64\RELEASE_VS2015x86 ^
  -t VS2015x86 -b RELEASE ^
  -p %WORKSPACE%\DuetPkg\DuetPkgX64.dsc -a X64 ^
  -D "EFI_SOURCE=%WORKSPACE%\edkcompatibilitypkg" ^
  -D "EDK_SOURCE=%WORKSPACE%\edkcompatibilitypkg" ^
  -D "TOOL_CHAIN_TAG=VS2015x86" ^
  -D "TOOLCHAIN=VS2015x86" ^
  -D "TARGET=RELEASE" ^
  -D "FAMILY=MSFT" ^
  -D "WORKSPACE=%WORKSPACE%" ^
  -D "EDK_TOOLS_PATH=%EDK_TOOLS_PATH%" ^
  -D "ARCH=X64" ^
  -D "ECP_SOURCE=%WORKSPACE%\edkcompatibilitypkg"
echo GENFDS_EXIT=%ERRORLEVEL%
if errorlevel 1 exit /b 92
echo POSTBUILD_START %DATE% %TIME%
call %WORKSPACE%\DuetPkg\PostBuild.bat -p DuetPkg\DuetPkgX64.dsc -a X64 -b RELEASE -t VS2015x86
echo POSTBUILD_EXIT=%ERRORLEVEL%
if errorlevel 1 exit /b 93
echo BUILD_FV_OK
exit /b 0
