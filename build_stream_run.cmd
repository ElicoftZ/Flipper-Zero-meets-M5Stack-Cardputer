@echo off
set MSYSTEM=
set MINGW_PREFIX=
set MSYS2_PATH_TYPE=
rem ESP-IDF v5.4.1 lives on D: (installed there to keep C: free).
set IDF_TOOLS_PATH=D:\Espressif
set PATH=D:\Espressif\tools\idf-python\3.11.2;D:\Espressif\tools\idf-git\2.44.0\cmd;%PATH%
call D:\Espressif\frameworks\esp-idf-v5.4.1\export.bat
idf.py -B build_cardputer_adv -DFLIPPER_BOARD=m5stack_cardputer_adv -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.m5stack_cardputer_adv" reconfigure build