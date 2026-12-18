@echo off
rem Host-side test for the NMEA parser and receiver probe in
rem components\furi_hal\furi_hal_gps.c.
rem
rem Compiles the REAL firmware source directly against the stub headers in
rem tests\host\gps_shim (fake UART, ticks, mutex, no ESP-IDF/FreeRTOS), then
rem feeds real $GPRMC/$GPGGA sentences and exercises the baud probe fallback.
rem No hardware.
setlocal
set ROOT=%~dp0..
pushd "%ROOT%"

set VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set VSDIR=%%i
if not defined VSDIR (
    echo No Visual Studio C toolchain found.
    popd
    exit /b 3
)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 (
    echo vcvars64 failed.
    popd
    exit /b 3
)

set OUT=tests\host\build\gps_parser_test.exe
set INC=/Itests\host\gps_shim /Icomponents\furi_hal
set SRC=tests\test_gps_parser.c
set DEF=/D_CRT_SECURE_NO_WARNINGS

if not exist tests\host\build mkdir tests\host\build
cl /nologo /std:c11 /W4 /WX- /O2 %DEF% /Fe:%OUT% /Fo:"tests\host\build\\" %INC% %SRC%
if errorlevel 1 (
    echo build failed.
    popd
    exit /b 1
)

%OUT%
set RC=%ERRORLEVEL%
popd
exit /b %RC%
