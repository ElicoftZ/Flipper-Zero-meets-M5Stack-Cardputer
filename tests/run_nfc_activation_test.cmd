@echo off
rem Host-side test for the ISO14443-3A activation state machine.
rem
rem Compiles the REAL components/nfc/protocols/iso14443_3a/iso14443_3a_poller_i.c
rem (plus the CRC and BitBuffer helpers it uses) against the shim headers in
rem tests\host\nfc_shim and the scripted PICC in the test file, then runs it.
rem No ESP-IDF, no FreeRTOS, no hardware.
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

set OUT=tests\host\nfc_activation_test.exe
set INC=/Itests\host\nfc_shim /Icomponents /Icomponents\nfc /Icomponents\nfc\protocols /Icomponents\nfc\protocols\iso14443_3a /Icomponents\nfc\helpers /Icomponents\toolbox
set SRC=tests\test_nfc_iso14443_3a_activation.c components\nfc\protocols\iso14443_3a\iso14443_3a_poller_i.c components\nfc\helpers\iso14443_crc.c components\toolbox\bit_buffer.c

cl /nologo /std:c11 /W4 /WX- /O2 /Fe:%OUT% /Fo:"tests\host\\" %INC% %SRC%
if errorlevel 1 (
    echo build failed.
    popd
    exit /b 1
)

%OUT%
set RC=%ERRORLEVEL%
popd
exit /b %RC%
