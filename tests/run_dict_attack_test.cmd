@echo off
rem Host-side lifetime test for the MIFARE Classic dictionary attack and the
rem plain Read path.
rem
rem Compiles the REAL firmware sources:
rem   applications\main\nfc\scenes\nfc_scene_mf_classic_dict_attack.c
rem   applications\main\nfc\scenes\nfc_scene_read.c
rem   applications\main\nfc\helpers\protocol_support\mf_classic\mf_classic.c
rem   applications\main\nfc\helpers\nfc_diag.c
rem   applications\main\nfc\helpers\protocol_support\nfc_protocol_support.c
rem     (the read-scene handlers only; the dispatcher pulls every protocol)
rem against the shim in tests\host\nfc_dict_shim, which tracks every
rem nfc_poller / KeysDict / Stream / bitmap allocation and fails the run on a
rem second free or on any use of a freed object.
rem
rem Every emitted line carries a #line directive, so a failure names the real
rem firmware file and line.
rem
rem Usage: run_dict_attack_test.cmd [--inject-stale-poller] [--inject-no-wupa]
rem   --inject-stale-poller neutralises, in the generated copy only, the
rem   "instance->poller = NULL;" reset after the read scene frees its poller.
rem   The firmware tree is never modified; this mode proves the harness still
rem   catches that regression (the Read -> Crack crash).
rem   --inject-no-wupa makes the generated copy of nfc_diag.c retry a HALTed
rem   tag with REQA instead of WUPA - that is the pre-fix probe, and also what
rem   the PN532 backend does with any short frame
rem   (components/furi_hal/furi_hal_nfc.c:3468).  The HALTed-tag sequences must
rem   catch it, otherwise the field report would not be covered.
setlocal enabledelayedexpansion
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

set PY=D:\Espressif\tools\idf-python\3.11.2\python.exe
if not exist "%PY%" set PY=python

set INJECT=0
if /I "%~1"=="--inject-stale-poller" set INJECT=1
if /I "%~1"=="--inject-no-wupa" set INJECT=2

if not exist tests\host\build mkdir tests\host\build

set GENARGS=
if "%INJECT%"=="1" set GENARGS=--inject-stale-poller
if "%INJECT%"=="2" set GENARGS=--inject-no-wupa
echo === generating units %GENARGS%
"%PY%" tests\host\gen_nfc_dict_units.py %GENARGS%
if errorlevel 1 (
    echo generation failed.
    popd
    exit /b 1
)

set OUT=tests\host\build\nfc_dict_attack_lifetime.exe
set INC=/Itests\host /Itests\host\nfc_dict_shim
set SRC=tests\test_nfc_dict_attack_lifetime.c tests\host\nfc_dict_shim\nfc_host_shim.c tests\host\build\units_attack.c tests\host\build\units_read.c tests\host\build\units_diag.c
set DEF=/D_CRT_SECURE_NO_WARNINGS

echo === build %OUT%
cl /nologo /std:c11 /W4 /WX- /O1 %DEF% /Fe:%OUT% /Fo:"tests\host\build\\" %INC% %SRC%
if errorlevel 1 (
    echo build failed.
    popd
    exit /b 1
)

if "%INJECT%"=="1" (
    echo.
    echo === stale-poller injection: the generated copy keeps the handle after the
    echo === read scene frees it; both read sequences must catch it.
    set CAUGHT=0
    "%OUT%" 7 1
    if errorlevel 1 set /a CAUGHT+=1
    echo.
    "%OUT%" 8 1
    if errorlevel 1 set /a CAUGHT+=1
    echo.
    if "!CAUGHT!"=="2" (
        echo PASS injection caught by both read sequences: the dictionary-attack
        echo      scene stops and frees the handle the read scene left dangling,
        echo      exactly as on hardware before the fix.
        popd
        exit /b 0
    )
    echo FAIL injection NOT caught ^(!CAUGHT!/2^)
    popd
    exit /b 1
)

if "%INJECT%"=="2" (
    echo.
    echo === no-WUPA injection: the generated copy re-sends REQA where nfc_diag.c
    echo === sends WUPA, so the HALTed tag is never woken.
    "%OUT%" 9
    set NINE=!ERRORLEVEL!
    echo.
    "%OUT%" 10
    set TEN=!ERRORLEVEL!
    echo.
    if "!NINE!"=="0" if not "!TEN!"=="0" (
        echo PASS injection caught by dict/halted-card-reset-noop: without the WUPA
        echo      retry the probe reports "no tag" with the tag on the coil, which
        echo      is the field report.  dict/halted-card-after-refused-auth still
        echo      passes, because a working front-end reset returns the PICC to IDLE.
        popd
        exit /b 0
    )
    echo FAIL injection NOT caught ^(halted-card=!NINE!, reset-noop=!TEN!^)
    popd
    exit /b 1
)

set FAILED=0
set DETECTED=0
set LAST=0
for /f "tokens=1 delims=	 " %%i in ('"%OUT%" --list') do set LAST=%%i
echo === sequences: 0..%LAST%
for /L %%n in (0,1,%LAST%) do (
    echo.
    "%OUT%" %%n
    set RC=!ERRORLEVEL!
    if "!RC!"=="0" (
        echo RESULT %%n PASS
    ) else if "!RC!"=="3" (
        echo RESULT %%n DETECTED ^(firmware defect reproduced^)
        set /a DETECTED+=1
    ) else (
        echo RESULT %%n FAIL
        set FAILED=1
    )
)

echo.
echo === summary: sequences 0..!LAST!, !DETECTED! reproduced a firmware defect, failed=!FAILED!
popd
if "!FAILED!"=="1" exit /b 1
exit /b 0
