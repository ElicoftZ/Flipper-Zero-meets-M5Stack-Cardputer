@echo off
rem Build and run the display reference diff without Python.
rem Same two steps tools/display_reference_diff.py performs:
rem   render.exe  - real u8g2 frames from the firmware's fonts and icons
rem   diff.exe    - the driver model, the metrics, the PNGs and the doc
rem The repo path must not contain spaces (cl /Fo needs a bare path).
setlocal
cd /d "%~dp0..\.."

set "VC=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VC%" set "VC=C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VC%" (
  echo no vcvars64.bat - edit VC= in this file
  exit /b 1
)
call "%VC%" >nul 2>&1 || exit /b 1

set "U=components\u8g2"
set "OUT=tools\display_ref_host"
if not exist "%OUT%\obj" mkdir "%OUT%\obj"
if not exist "%OUT%\out" mkdir "%OUT%\out"
if not exist "docs\img\display_ref" mkdir "docs\img\display_ref"

set "INC=/I%OUT% /Icomponents\gui /Icomponents\assets /Icomponents\heatshrink /I%U%"

cl /nologo /W4 /O2 /D_CRT_SECURE_NO_WARNINGS %INC% /Fo%OUT%\obj\ ^
  tools\display_reference_render.c %OUT%\u8g2_stubs.c ^
  %U%\u8g2_fonts.c %U%\u8g2_setup.c %U%\u8g2_font.c %U%\u8g2_hvline.c ^
  %U%\u8g2_ll_hvline.c %U%\u8g2_buffer.c %U%\u8g2_intersection.c ^
  %U%\u8g2_box.c %U%\u8g2_circle.c %U%\u8g2_line.c %U%\u8g2_bitmap.c ^
  %U%\u8g2_d_memory.c %U%\u8x8_setup.c %U%\u8x8_cad.c %U%\u8x8_display.c ^
  %U%\u8x8_byte.c %U%\u8x8_gpio.c %U%\u8x8_8x8.c ^
  components\heatshrink\heatshrink_decoder.c components\assets\assets_icons.c ^
  /Fe:%OUT%\render.exe || exit /b 1

cl /nologo /W4 /O2 /D_CRT_SECURE_NO_WARNINGS /Fo%OUT%\obj\ ^
  tools\display_reference_diff.c /Fe:%OUT%\diff.exe || exit /b 1

%OUT%\render.exe %OUT%\out || exit /b 1
%OUT%\diff.exe --frames %OUT%\out --png docs\img\display_ref --md docs\DISPLAY_REFERENCE_DIFF.md
