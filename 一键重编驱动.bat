@echo off
setlocal
title BaiZe WDM - rebuild driver + sign + refresh packages
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0build_driver.ps1" %*
echo.
pause
