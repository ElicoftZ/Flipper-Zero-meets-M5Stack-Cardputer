@echo off
REM Build the firmware for the QEMU machine (esp32s3) with the QEMU overlay
REM actually applied.
REM
REM Why SDKCONFIG is redirected: ESP-IDF only reads SDKCONFIG_DEFAULTS when it
REM creates a *new* sdkconfig. The repository already carries a real-hardware
REM sdkconfig (USB-Serial-JTAG console, bootloader log level NONE), and pointing
REM the QEMU build at it silently keeps those settings forever -- an edit to
REM sdkconfig.qemu then never reaches the generated config. Keeping the generated
REM file inside build_qemu and regenerating it whenever one of the defaults
REM overlays is newer means sdkconfig.qemu is the source of truth for the
REM emulator build, and the real-hardware sdkconfig is never touched.
setlocal
set IDF_TOOLS_PATH=D:\Espressif
set PATH=D:\Espressif\tools\idf-python\3.11.2;%PATH%
call D:\Espressif\frameworks\esp-idf-v5.4.1\export.bat >nul || exit /b 1
cd /d "%~dp0.."

set "GEN=build_qemu\sdkconfig"
set "DEFAULTS=sdkconfig.defaults sdkconfig.defaults.esp32s3 sdkconfig.defaults.m5stack_cardputer_adv sdkconfig.qemu"
if exist "%GEN%" (
    powershell -NoProfile -Command ^
        "$g='%GEN%'; $t=(Get-Item $g).LastWriteTime; foreach($f in '%DEFAULTS%'.Split(' ')){ if((Test-Path $f) -and (Get-Item $f).LastWriteTime -gt $t){ Write-Host ('[qemu_build] ' + $f + ' is newer than ' + $g + ' -- regenerating'); Remove-Item $g -Force; break } }"
)

idf.py -B build_qemu -DSDKCONFIG=build_qemu/sdkconfig -DFLIPPER_BOARD=m5stack_cardputer_adv -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.m5stack_cardputer_adv;sdkconfig.qemu" build
exit /b %ERRORLEVEL%
