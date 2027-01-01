@echo off
chcp 65001 >nul 2>&1
title BaiZe endpoint format tool
setlocal enabledelayedexpansion

set "PS1=%~dp0set_default_format.ps1"
set "PS1COM=%~dp0set_default_format_com.ps1"
if not exist "%PS1%" (
  echo [ERROR] set_default_format.ps1 not found next to this file.
  echo         Keep the two files in the same folder.
  goto :end
)

fltmc >nul 2>&1
if errorlevel 1 (
  echo Requesting administrator rights...
  set "SELF=%~f0"
  powershell -NoProfile -ExecutionPolicy Bypass -Command "Start-Process -FilePath $env:SELF -Verb RunAs"
  goto :end
)

set "SCOPE=All"
set "SCOPETXT=all endpoints (Play + Mic)"

:menu
cls
echo ==================================================================
echo  BaiZe endpoint default format tool
echo ==================================================================
echo.
echo   Scope : %SCOPETXT%
echo.
echo   1)  24bit / 44100Hz        (music, CD rate)
echo   2)  24bit / 48000Hz        (driver default, recommended)
echo   3)  24bit / 88200Hz
echo   4)  24bit / 96000Hz
echo   5)  24bit / 176400Hz
echo   6)  24bit / 192000Hz
echo   7)  32bit / 48000Hz        (high-precision 32-bit PCM)
echo   8)  CUSTOM  - choose bit depth (24/32) and sample rate
echo.
echo   S)  switch scope            (all / Play only / Mic only)
echo   L)  show current format only (no change)
echo   D)  DIAGNOSE - list EVERY format property (registry, per endpoint) (use if the Sound panel still shows the old value)
echo   R)  reset to driver default (delete custom values)
echo   0)  exit
echo.
echo   Note: Both Play and Mic endpoints support 44100/48000/88200/96000/176400/192000 Hz
echo         at 24-bit or 32-bit PCM, 2ch (build 49 unlocked 192 kHz on Mic).
echo         Other rates give no sound: the endpoint refuses the format.
echo.
set "CH="
set /p "CH=Choose (1-8 / S / L / D / R / 0): "
if /i "%CH%"=="0" goto :end
if /i "%CH%"=="L" goto :list
if /i "%CH%"=="D" goto :dump
if /i "%CH%"=="S" goto :scope
if /i "%CH%"=="R" goto :reset

rem P1-11 (build 35): the "&" here is a COMMAND SEPARATOR, not part of the if
rem body.  cmd parsed "if ... set ..." and then ran "goto :run" unconditionally,
rem so every unmatched choice fell through to :run with a stale or empty ARGS --
rem 3..7 silently applied 48000/24 and 8 never reached :custom.  Parenthesise the
rem body so both commands belong to the if.
if "%CH%"=="1" (set "ARGS=-Rate 44100 -Bits 24" & goto :run)
if "%CH%"=="2" (set "ARGS=-Rate 48000 -Bits 24" & goto :run)
if "%CH%"=="3" (set "ARGS=-Rate 88200 -Bits 24" & goto :run)
if "%CH%"=="4" (set "ARGS=-Rate 96000 -Bits 24" & goto :run)
if "%CH%"=="5" (set "ARGS=-Rate 176400 -Bits 24" & goto :run)
if "%CH%"=="6" (set "ARGS=-Rate 192000 -Bits 24" & goto :run)
if "%CH%"=="7" (set "ARGS=-Rate 48000 -Bits 32" & goto :run)
if "%CH%"=="8" goto :custom
goto :menu

:custom
echo.
echo   ---- CUSTOM FORMAT ----
echo   Supported bit depths : 24  32
set "B="
set /p "B=  Bit depth (24/32) [24]: "
if "%B%"=="" set "B=24"
if not "%B%"=="24" if not "%B%"=="32" (echo   [ERROR] bit depth must be 24 or 32 & pause & goto :menu)
echo   Common sample rates: 44100  48000  88200  96000  176400  192000
set "R="
set /p "R=  Sample rate (Hz) [48000]: "
if "%R%"=="" set "R=48000"
powershell -NoProfile -Command "if(-not ($env:R -match '^[0-9]+$')){exit 1}"
if errorlevel 1 (echo   [ERROR] sample rate must be a number & pause & goto :menu)
set "ARGS=-Rate %R% -Bits %B%"
goto :run

:scope
echo.
echo   Which endpoints?
echo     1) all  (Play 1-4 + Mic 1-4)
echo     2) Play 1-4 only
echo     3) Mic 1-4 only
set "SC="
set /p "SC=  Choose [1/2/3]: "
rem same "&" trap as the format menu: without the parentheses SCOPETXT was
rem overwritten every time (it always ended up "Mic 1-4 only").
if "%SC%"=="1" (set "SCOPE=All"  & set "SCOPETXT=all endpoints (Play + Mic)")
if "%SC%"=="2" (set "SCOPE=Play" & set "SCOPETXT=Play 1-4 only")
if "%SC%"=="3" (set "SCOPE=Mic"  & set "SCOPETXT=Mic 1-4 only")
goto :menu

:list
echo.
powershell -NoProfile -ExecutionPolicy Bypass -File "%PS1%" -ListOnly
goto :end

:reset
echo.
echo   This deletes the custom default-format values; Windows will then pick the
echo   driver's own default again (normally 48kHz / 24bit).
set "RC="
set /p "RC=  Continue? (y/N): "
if /i not "%RC%"=="y" goto :menu
powershell -NoProfile -ExecutionPolicy Bypass -File "%PS1%" -Reset -Only %SCOPE%
goto :end

:run
echo.
if exist "%PS1COM%" (
  echo   [1/2] official COM channel ^(IPropertyStore - the audio service accepts this^)
  powershell -NoProfile -ExecutionPolicy Bypass -File "%PS1COM%" %ARGS% -Only %SCOPE% -NoPause
  echo.
  echo   [2/2] registry backup channel
)
powershell -NoProfile -ExecutionPolicy Bypass -File "%PS1%" %ARGS% -Only %SCOPE%
goto :end

:dump
echo.
echo   Listing EVERY format property of every BaiZe endpoint...
echo   (anything still showing 32bit / 192000Hz is what the Sound panel reads)
echo.
powershell -NoProfile -ExecutionPolicy Bypass -File "%PS1%" -ListOnly -DumpAll
goto :end

:end
echo.
echo Press any key to close.
pause >nul
