@echo off
setlocal
title BaiZe WDM - one-click install (driver + VST3 plugins + renamer)
set "SELF=%~f0"

net session >nul 2>&1
if not "%errorlevel%"=="0" (
    echo Requesting administrator privileges ...
    powershell -NoProfile -ExecutionPolicy Bypass -Command "Start-Process -FilePath $env:SELF -ArgumentList '%*' -Verb RunAs"
    exit /b
)

powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0baize_install.ps1" %*
echo.
echo (exit code: %errorlevel%   2 = reboot and run this again)
pause
