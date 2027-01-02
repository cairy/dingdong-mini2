@echo off
setlocal
cd /d "%~dp0.."
set "FEL=vendor\a1\sunxi-tools-mingw64-530adfa\sunxi-fel.exe"
set "DIR=vendor\a1\linux"
set "UB=%DIR%\u-boot-a1_linux.bin"
set "KERNEL=%DIR%\zImage"
set "ROOTFS=%DIR%\rootfs.cpio.gz"
set "DTB=%DIR%\sun8i-a33-a1.dtb"
for %%F in ("%FEL%" "%UB%" "%KERNEL%" "%ROOTFS%" "%DTB%") do (
  if not exist "%%~F" (
    echo Missing %%~F
    pause
    exit /b 1
  )
)
echo [1/3] Checking FEL device...
"%FEL%" -v ver
if errorlevel 1 (
  echo.
  echo FEL device not found. Make sure the speaker is in FEL mode and uses the WinUSB driver.
  pause
  exit /b 1
)
echo.
echo [2/3] Loading U-Boot, zImage, rootfs and DTB into RAM over FEL...
echo Keep USB and 15V power connected. Do not unplug while this runs (about 30-90 s).
"%FEL%" -v -p uboot "%UB%" write 0x42000000 "%KERNEL%" write 0x43000000 "%ROOTFS%" write 0x44000000 "%DTB%"
if errorlevel 1 (
  echo.
  echo FEL upload failed. Power-cycle the speaker back into FEL and retry.
  pause
  exit /b 1
)
echo.
echo [3/3] U-Boot is starting the kernel. Wait about 30 s, then check Windows:
echo   - a new COM port (USB serial device) for the shell, login: root / a1
echo   - a new RNDIS network adapter (192.168.7.x), then: ssh root@192.168.7.2
echo First boot prints nothing; open the COM port and press Enter to get the login prompt.
pause
