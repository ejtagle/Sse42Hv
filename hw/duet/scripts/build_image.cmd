@echo off
@REM Build out\Sse42Hv_DUET.img from the RELEASE firmware volume.
@REM
@REM Prerequisites, in order:
@REM   build_duet_rel.cmd  - compiles every module.  It exits 1 at its own
@REM                         GenFds step (the frozen bt32 GenFds cannot import
@REM                         itself under the installed Python); that is the
@REM                         known/expected failure, not a compile error.
@REM   build_fv.cmd        - GenFds + PostBuild with the era-correct Python 2.7.
@REM
@REM Then this script lays out the FAT32 image.  Deterministic: rebuilding from
@REM the same FV + launcher + driver produces the same sha256.
setlocal
set ROOT=C:\Users\ejtagle\Documents\deepseek-harness\default-workspace
set DUET_FV=%ROOT%\work\duet\edk2-201808\Build\DuetPkgX64\RELEASE_VS2015x86\FV
set DUET_LAUNCHER=%ROOT%\work\duet\edk2-201808\Build\DuetPkgX64\RELEASE_VS2015x86\X64\DuetPkg\Launcher\Launcher\DEBUG\Sse42HvLauncher.efi
set DUET_OUT=%ROOT%\out\Sse42Hv_DUET.img
set DUET_NVTEST_RT=
python "%ROOT%\work\duet\mkduet.py"
exit /b %ERRORLEVEL%
