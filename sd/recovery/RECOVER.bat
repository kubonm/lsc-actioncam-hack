@echo off
title LSC camera recovery
cd /d "%~dp0"
python --version >nul 2>&1 || (echo Python 3 is required: https://www.python.org & pause & exit /b 1)
python recover.py %*
echo.
pause
