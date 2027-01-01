@echo off
setlocal
title BaiZe - collect BSOD dumps
set "SELF=%~f0"

net session >nul 2>&1
if not "%errorlevel%"=="0" (
    echo Requesting administrator privileges ...
    powershell -NoProfile -ExecutionPolicy Bypass -Command "Start-Process -FilePath $env:SELF -ArgumentList '%*' -Verb RunAs"
    exit /b
)

powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0baize_getdump.ps1" %*
echo.
pause
