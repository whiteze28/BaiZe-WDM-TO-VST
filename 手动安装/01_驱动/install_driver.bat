@echo off
REM ============================================================
REM  BaiZe WDM driver manual install helper (test-signed).
REM  Run as Administrator.  Optional -- you can also do the steps
REM  by hand (see 安装说明.txt).
REM ============================================================
setlocal
echo.
echo  ============================================
echo   BaiZe WDM driver install (test-signed)
echo  ============================================
echo.
echo  [1/5] Enable test signing mode...
bcdedit /set testsigning on

echo  [2/5] Install test certificate (Root + TrustedPublisher)...
certutil -addstore Root WDKTestCert.cer
certutil -addstore TrustedPublisher WDKTestCert.cer

echo  [3/5] Install driver + create ROOT device...
devcon install BaiZeWdmDriver.inf ROOT\BaiZeWdmDriver

echo  [4/5] Apply endpoint names (auto re-applied at every logon)...
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0..\03_端点改名\install_task.ps1"

echo  [5/5] Done.
echo.
echo  NOTE: if this is the FIRST install, please REBOOT now so test
echo  signing takes effect, then run this batch ONE more time to
echo  finish the driver installation (devices will appear after).
echo.
pause
