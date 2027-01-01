@echo off
REM ============================================================
REM  BaiZe WDM driver manual install helper (test-signed).
REM  Run as Administrator.  Optional -- you can also do the steps
REM  by hand (see the install guide).
REM ============================================================
setlocal
pushd "%~dp0" || (echo [ERROR] cannot enter script directory & pause & exit /b 1)
echo.
echo  ============================================
echo   BaiZe WDM driver install (test-signed)
echo  ============================================
echo.
echo  [1/5] Enable test signing mode...
bcdedit /set testsigning on
if errorlevel 1 (echo [ERROR] bcdedit failed & goto :fail)

echo  [2/5] Install test certificate (Root + TrustedPublisher)...
certutil -addstore Root WDKTestCert.cer
if errorlevel 1 (echo [ERROR] certutil Root failed & goto :fail)
certutil -addstore TrustedPublisher WDKTestCert.cer
if errorlevel 1 (echo [ERROR] certutil TrustedPublisher failed & goto :fail)

echo  [3/5] Install driver + create ROOT device...
devcon install BaiZeWdmDriver.inf ROOT\BaiZeWdmDriver
if errorlevel 1 if not errorlevel 2 (echo [ERROR] devcon install failed & goto :fail)

echo  [4/5] Apply endpoint names (auto re-applied at every logon)...
for /d %%D in ("%~dp0..\03_*") do powershell -NoProfile -ExecutionPolicy Bypass -File "%%~fD\install_task.ps1"
if errorlevel 1 echo [WARN] endpoint rename task returned an error (continuing)

echo  [5/5] Done.
echo.
echo  NOTE: if this is the FIRST install, please REBOOT now so test
echo  signing takes effect, then run this batch ONE more time to
echo  finish the driver installation (devices will appear after).
echo.
popd
pause
exit /b 0

:fail
popd
pause
exit /b 1
