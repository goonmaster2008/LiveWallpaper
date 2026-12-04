@echo off
setlocal
set "MINGW=C:\TDM-GCC-64\bin"

echo Building LiveWallpaper.exe for Windows 10 LTSC 2019 (17763 x64)...
"%MINGW%\g++.exe" -O2 -std=c++17 -municode -mwindows ^
  -Wall -Wextra ^
  src\main.cpp src\gui.cpp ^
  -o LiveWallpaper.exe ^
  -lole32 -luuid -luser32 -lgdi32 -lshell32 -lcomdlg32 ^
  -lmfplat -lmfreadwrite -lmfuuid -lmf ^
  -ld2d1 -ldwrite -ldwmapi

if errorlevel 1 (
  echo.
  echo BUILD FAILED
) else (
  echo.
  echo BUILD OK -^> LiveWallpaper.exe
)
endlocal
