@echo off
set "IDF_TOOLS_PATH=C:\Espressif"
set "PATH=C:\Espressif\tools\idf-python\3.11.2;C:\Espressif\tools\idf-git\2.44.0\cmd;%PATH%"
call C:\Espressif\frameworks\esp-idf-v5.4.4\export.bat
cd /d C:\Users\lfe\Desktop\Smart_Desktop
idf.py build
