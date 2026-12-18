@echo off
rem ESP32-C5 jammer build helper.
rem Requires ESP-IDF v5.5.2: v5.4.1 only has preview (rev <= 0.99) C5 support and
rem refuses to boot an image on production rev v1.0 silicon.
rem Point IDF_FRAMEWORK / IDF_PY_ENV at your install if it is not D:\Espressif.
setlocal
set "IDF_FRAMEWORK=D:\Espressif\frameworks\esp-idf-v5.5.2"
set "IDF_PY_ENV=D:\Espressif\python_env\idf5.5_py3.11_env"
set "IDF_TOOLS_PATH=D:\Espressif"
set "IDF_PYTHON_ENV_PATH=%IDF_PY_ENV%"
set "IDF_PATH=%IDF_FRAMEWORK%"

rem ESP-IDF refuses to run under an MSYS shell; clear the marker.
set "MSYSTEM="

set "ESP_ROM_ELF_DIR=%IDF_TOOLS_PATH%\tools\esp-rom-elfs\20241011"
set "PATH=%IDF_PY_ENV%\Scripts;%IDF_TOOLS_PATH%\tools\riscv32-esp-elf\esp-14.2.0_20251107\riscv32-esp-elf\bin;%IDF_TOOLS_PATH%\tools\cmake\3.30.2\bin;%IDF_TOOLS_PATH%\tools\ninja\1.12.1;%IDF_TOOLS_PATH%\tools\idf-exe\1.0.3;%IDF_TOOLS_PATH%\tools\idf-python;%PATH%"

cd /d "%~dp0c5"
"%IDF_PY_ENV%\Scripts\python.exe" "%IDF_FRAMEWORK%\tools\idf.py" %*
endlocal
