@echo off
rem Register the BaiZeEndpointRenamer logon task and apply names once now.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install_task.ps1"
pause
