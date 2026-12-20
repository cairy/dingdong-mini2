@echo off
rem Check the local flashing prerequisites (no device needed).
setlocal
for %%I in ("%~dp0..") do set "ROOT=%%~fI"
set "PY=%ROOT%\vendor\venv\Scripts\python.exe"
if not exist "%PY%" (
  echo Missing Python venv: %PY%
  echo Create it with: python -m venv "%ROOT%\vendor\venv"
  pause
  exit /b 1
)
"%PY%" "%~dp0check_ready.py"
set "RC=%ERRORLEVEL%"
pause
exit /b %RC%
