@echo off
rem Build the Cardputer ADV firmware with the LoRa/RANGE pass applied.
rem Same recipe as the project notes; the log is what the report quotes.
set MSYSTEM=
set MINGW_PREFIX=
set MSYS2_PATH_TYPE=
set IDF_TOOLS_PATH=D:\Espressif
set PATH=D:\Espressif\tools\idf-python\3.11.2;D:\Espressif\tools\idf-git\2.44.0\cmd;%PATH%
call D:\Espressif\frameworks\esp-idf-v5.4.1\export.bat
idf.py -B build_wr -DFLIPPER_BOARD=m5stack_cardputer_adv -DGUI_STATUS_STRIP=ON -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.m5stack_cardputer_adv" build > C:\Users\Eli\Downloads\flipper\build_lora_range.log 2>&1
echo EXIT=%ERRORLEVEL%
