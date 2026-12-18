@echo off
rem Local firmware build for the Cardputer port. Mirrors build_adv.bat but with
rem the D: install; extra idf.py arguments are forwarded.
setlocal
set "MSYSTEM="
set "IDF_FRAMEWORK=D:\Espressif\frameworks\esp-idf-v5.4.1"
set "IDF_PY_ENV=D:\Espressif\python_env\idf5.4_py3.11_env"
set "IDF_TOOLS_PATH=D:\Espressif"
set "IDF_PATH=%IDF_FRAMEWORK%"
set "IDF_PYTHON_ENV_PATH=%IDF_PY_ENV%"
set "ESP_ROM_ELF_DIR=%IDF_TOOLS_PATH%\tools\esp-rom-elfs\20241011"
set "PATH=%IDF_PY_ENV%\Scripts;%IDF_TOOLS_PATH%\tools\xtensa-esp-elf\esp-14.2.0_20241119\xtensa-esp-elf\bin;%IDF_TOOLS_PATH%\tools\riscv32-esp-elf\esp-14.2.0_20241119\riscv32-esp-elf\bin;%IDF_TOOLS_PATH%\tools\cmake\3.30.2\bin;%IDF_TOOLS_PATH%\tools\ninja\1.12.1;%IDF_TOOLS_PATH%\tools\idf-exe\1.0.3;%PATH%"

cd /d "%~dp0.."
"%IDF_PY_ENV%\Scripts\python.exe" "%IDF_FRAMEWORK%\tools\idf.py" -B build_cardputer_adv -DFLIPPER_BOARD=m5stack_cardputer_adv "-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.m5stack_cardputer_adv" %*
endlocal
