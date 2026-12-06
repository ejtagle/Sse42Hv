@echo off
rem One-command entry point for the Windows symbol pipeline.
rem   tools\winsyms.cmd                 -> extract + fetch + resolve + KD RIP (same as `all`)
rem   tools\winsyms.cmd resolve winload 0x1FE2936 --base 0x1FAA000
rem   tools\winsyms.cmd kdrip bochstest\com1_w_v25w2.out
setlocal
pushd "%~dp0.."
if "%~1"=="" (
    python tools\win_syms.py all
) else (
    python tools\win_syms.py %*
)
set RC=%ERRORLEVEL%
popd
exit /b %RC%
