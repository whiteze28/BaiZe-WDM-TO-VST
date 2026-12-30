@echo off
chcp 65001 >nul 2>&1
title BaiZe WDM IPC self-check
setlocal
set "PS1=%~dp0diag_ipc.ps1"

if not exist "%PS1%" (
  echo [ERROR] diag_ipc.ps1 not found next to this file:
  echo         %PS1%
  echo.
  echo Make sure 诊断IPC.bat and diag_ipc.ps1 are in the SAME folder.
  goto :end
)

rem --- elevate if we are not admin (fltmc works on all supported Windows) ---
fltmc >nul 2>&1
if errorlevel 1 (
  echo Requesting administrator rights...
  set "SELF=%~f0"
  powershell -NoProfile -ExecutionPolicy Bypass -Command "Start-Process -FilePath $env:SELF -Verb RunAs"
  goto :end
)

echo Running IPC self-check (this takes a few seconds)...
echo.
powershell -NoProfile -ExecutionPolicy Bypass -File "%PS1%"
echo.
echo [exit code: %errorlevel%]

:end
echo.
echo Window will stay open. Press any key to close.
pause >nul
