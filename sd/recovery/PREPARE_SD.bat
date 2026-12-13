@echo off
title Prepare recovery SD card
cd /d "%~dp0"
set /p DRIVE=SD card drive letter (for example D:): 
python prepare_sd.py %DRIVE%
echo.
pause
