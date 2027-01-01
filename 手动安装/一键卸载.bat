@echo off
setlocal
title BaiZe WDM - one-click uninstall
set "SELF=%~f0"

net session >nul 2>&1
if not "%errorlevel%"=="0" (
    echo Requesting administrator privileges ...
    powershell -NoProfile -ExecutionPolicy Bypass -Command "Start-Process -FilePath $env:SELF -ArgumentList '%*' -Verb RunAs"
    exit /b
)

powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0baize_uninstall.ps1" %*
echo.
echo (exit code: %errorlevel%)
pause
