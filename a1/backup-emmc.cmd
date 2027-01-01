@echo off
setlocal
cd /d "%~dp0.."
echo This must be run as Administrator (right-click - Run as administrator).
python a1\emmc-backup.py %*
pause
