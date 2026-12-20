@echo off
rem Wait for MT8516 BROM and lock it by disabling the watchdog.
rem First run (before Zadig): handshakes over the COM port and keeps the device
rem parked in BROM so you can switch its driver to WinUSB in Zadig.
rem Second run (after Zadig): verifies WinUSB + BROM communication.
setlocal
for %%I in ("%~dp0..") do set "ROOT=%%~fI"
set "PY=%ROOT%\vendor\venv\Scripts\python.exe"
set "SCRIPT=%ROOT%\vendor\mt8516-speaker-firmware\tools\nand-reader\wait_brom.py"
if not exist "%PY%" (
  echo Missing Python venv: %PY%
  pause
  exit /b 1
)
echo.
echo [BROM] Keep the speaker powered off, run this script first, then hold [Vol+] + [Vol-]
echo [BROM] and plug in the data USB cable.
echo.
"%PY%" "%SCRIPT%" --mtkclient "%ROOT%\vendor\mtkclient" %*
set "RC=%ERRORLEVEL%"
echo.
echo Exit code: %RC%
pause
exit /b %RC%
