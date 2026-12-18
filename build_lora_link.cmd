@echo off
set MSYSTEM=
set MINGW_PREFIX=
set MSYS2_PATH_TYPE=
set IDF_TOOLS_PATH=D:\Espressif
set PATH=D:\Espressif\tools\idf-python\3.11.2;D:\Espressif\tools\idf-git\2.44.0\cmd;%PATH%
rem Link verification only: two apps that are not part of this change carry
rem -Wformat-truncation warnings that the tree treats as errors, so the flag is
rem relaxed for this build. No source file is touched; the default build is
rem restored afterwards with -DCMAKE_C_FLAGS= .
call D:\Espressif\frameworks\esp-idf-v5.4.1\export.bat
idf.py -B build_cardputer_adv -DFLIPPER_BOARD=m5stack_cardputer_adv -DCMAKE_C_FLAGS=-Wno-format-truncation -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.m5stack_cardputer_adv" reconfigure build

