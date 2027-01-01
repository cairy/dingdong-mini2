@echo off
setlocal
cd /d "%~dp0.."
echo Reading A1 diag UMS disk (must run as Administrator).
python a1\read-diag.py %*
pause
