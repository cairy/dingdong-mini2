@echo off
rem One-click A-plan setup wizard for DingDong mini2:
rem   1) full 128 MB read-only NAND backup + hardware gate
rem   2) flash 2018 baseline + universal root/SSH USRDATA, align Slot A,
rem      verify MTD10 health, expand /data/opt and /data/models
rem Backups are written under <repo>\backups\<timestamp>.
setlocal
for %%I in ("%~dp0..") do set "ROOT=%%~fI"
set "PY=%ROOT%\vendor\venv\Scripts\python.exe"
set "REPO=%ROOT%\vendor\mt8516-speaker-firmware"
if not exist "%PY%" (
  echo Missing Python venv: %PY%
  pause
  exit /b 1
)
if not exist "%REPO%\dingdong_setup.py" (
  echo Missing reference firmware repo: %REPO%
  pause
  exit /b 1
)
if not exist "%ROOT%\backups" mkdir "%ROOT%\backups"
for /f %%i in ('powershell -NoProfile -Command "Get-Date -Format yyyyMMdd-HHmmss"') do set "TS=%%i"
if "%TS%"=="" set "TS=manual"
set "BACKUP_DIR=%ROOT%\backups\%TS%"
echo.
echo [Setup] Backup directory: %BACKUP_DIR%
echo [Setup] Do NOT unplug the speaker while backup or flashing is running.
echo.
"%PY%" "%REPO%\dingdong_setup.py" --mtkclient "%ROOT%\vendor\mtkclient" --adb "%ROOT%\vendor\platform-tools\adb.exe" --fastboot "%ROOT%\vendor\platform-tools\fastboot.exe" --backup-dir "%BACKUP_DIR%" %*
set "RC=%ERRORLEVEL%"
echo.
echo Exit code: %RC%
echo Backup directory: %BACKUP_DIR%
pause
exit /b %RC%
