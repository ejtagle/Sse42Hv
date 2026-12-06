@echo off
REM Build ACPICA's iasl.exe with MSVC (no project files) and install it where
REM EDK2 expects it: BaseTools\Bin\Win32\iasl.exe
setlocal

set ROOT=%~dp0..
set ACPICA=%ROOT%\edkenv\acpica
set EDKBIN=%ROOT%\edkenv\edk2\BaseTools\Bin\Win32
set OBJ=%ROOT%\acpica_obj
set LOG=%ROOT%\acpica_build.log

if exist "%OBJ%" rmdir /s /q "%OBJ%"
mkdir "%OBJ%"
cd /d "%ACPICA%"

echo === compiling === > "%LOG%"
REM iasl = compiler + common + components (minus the kernel debugger) + the
REM Windows OS services layer.
(for /r source\compiler %%f in (*.c) do @echo "%%f") | findstr /v /i "\dtcompilerparser.c \dtparser.c \dtcompile.c \dtexpress.c \dtfield.c \dtio.c \dtsubtable.c \dttable.c \dtutils.c \dtwalk.c" >> "%OBJ%\sources.rsp"
(for /r source\common %%f in (*.c) do @echo "%%f") >> "%OBJ%\sources.rsp"
(for /r source\components %%f in (*.c) do @echo "%%f") >> "%OBJ%\sources.rsp"
echo "source\os_specific\service_layers\oswinxf.c" >> "%OBJ%\sources.rsp"

cl /nologo /c /O2 /W1 /DACPI_ASL_COMPILER /DACPI_APPLICATION /DWIN64 /D_CONSOLE ^
   /Isource\include /Isource\os_specific\service_layers ^
   /Fo"%OBJ%\\" @%OBJ%\sources.rsp >> "%LOG%" 2>&1
if errorlevel 1 goto failed

echo === linking === >> "%LOG%"
link /nologo /OUT:"%OBJ%\iasl.exe" /SUBSYSTEM:CONSOLE "%OBJ%\*.obj" >> "%LOG%" 2>&1
if errorlevel 1 goto failed

copy /y "%OBJ%\iasl.exe" "%EDKBIN%\iasl.exe" >nul
echo.
echo iasl built: %EDKBIN%\iasl.exe
exit /b 0

:failed
echo.
echo BUILD FAILED - see %LOG%
exit /b 1
