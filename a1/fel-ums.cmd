@echo off
setlocal
cd /d "%~dp0.."
set "FEL=vendor\a1\sunxi-tools-mingw64-530adfa\sunxi-fel.exe"
set "IMG=vendor\a1\uboot\u-boot-a1_backup_456.bin"
if not "%~1"=="" set "IMG=%~1"
if not exist "%FEL%" (
  echo Missing %FEL%
  pause
  exit /b 1
)
if not exist "%IMG%" (
  echo Missing %IMG%
  pause
  exit /b 1
)
echo [1/2] Checking FEL device...
"%FEL%" -v ver
if errorlevel 1 (
  echo.
  echo FEL device not found. Make sure the speaker is in FEL mode and the
  echo device uses the WinUSB driver (Zadig).
  pause
  exit /b 1
)
echo.
echo [2/2] Booting U-Boot with read-only eMMC UMS...
echo Keep USB and 15V power connected. Windows should show a new read-only disk.
"%FEL%" -v uboot "%IMG%"
pause
