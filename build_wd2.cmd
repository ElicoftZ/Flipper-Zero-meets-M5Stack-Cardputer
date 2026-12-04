@echo off
set MSYSTEM=
set MINGW_PREFIX=
set MSYS2_PATH_TYPE=
set IDF_TOOLS_PATH=D:\Espressif
set PATH=D:\Espressif\tools\idf-python\3.11.2;D:\Espressif\tools\idf-git\2.44.0\cmd;%PATH%
call D:\Espressif\frameworks\esp-idf-v5.4.1\export.bat
idf.py -B build_wd2 reconfigure > C:\Users\Eli\Downloads\flipper\build_wd2_reconf.log 2>&1
idf.py -B build_wd2 build