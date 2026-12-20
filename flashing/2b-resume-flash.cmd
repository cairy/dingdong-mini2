@echo off
rem Resume the A-plan flash using an existing verified backup.
rem Usage:
rem   2b-resume-flash.cmd                    (uses the latest backup under backups\)
rem   2b-resume-flash.cmd backups\<stamp>    (uses the specified backup)
setlocal EnableExtensions
for %%I in ("%~dp0..") do set "ROOT=%%~fI"
set "PY=%ROOT%\vendor\venv\Scripts\python.exe"
set "REPO=%ROOT%\vendor\mt8516-speaker-firmware"

set "BACKUP_DIR="
if not "%~1"=="" set "BACKUP_DIR=%~f1"
if not defined BACKUP_DIR (
  for /f "delims=" %%D in ('dir /b /ad /o-n "%ROOT%\backups" 2^>nul') do (
    if not defined BACKUP_DIR set "BACKUP_DIR=%ROOT%\backups\%%D"
  )
)
if not defined BACKUP_DIR (
  echo No backup directory found under "%ROOT%\backups".
  echo Run 2-flash-a-baseline.cmd first to create a read-only NAND backup.
  pause
  exit /b 1
)
if not exist "%BACKUP_DIR%\extracted\partitions" (
  echo Backup partitions not found under: %BACKUP_DIR%
  pause
  exit /b 1
)

echo.
echo [Resume] Using backup: %BACKUP_DIR%
echo [Resume] UNPLUG the speaker USB cable BEFORE pressing any key.
echo [Resume] Then wait for "Waiting for NEW 0E8D:0003", hold [Vol+]+[Vol-] and plug in.
echo [Resume] Do NOT unplug or touch the cable while flashing.
echo.
"%PY%" "%REPO%\dingdong_setup.py" --skip-backup --backup-dir "%BACKUP_DIR%" --mtkclient "%ROOT%\vendor\mtkclient" --adb "%ROOT%\vendor\platform-tools\adb.exe" --fastboot "%ROOT%\vendor\platform-tools\fastboot.exe"
set "RC=%ERRORLEVEL%"
echo.
echo Exit code: %RC%
echo Backup directory: %BACKUP_DIR%
pause
exit /b %RC%
