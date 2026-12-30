@echo off
setlocal
title BaiZe WDM - rebuild everything (low CPU load)
cd /d "%~dp0"
REM 低占用重编：驱动 + 两个 VST3 插件 + .cat 签名 + 客户安装器
REM 想更快但更吃 CPU： 一键重编全部.bat -Jobs 4 -HighPriority
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0build_driver.ps1" -WithPlugins -WithInstaller %*
echo.
echo (exit code: %errorlevel%)
pause
