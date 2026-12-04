@echo off
setlocal
pushd "%~dp0.." || exit /b 1
set "MINGW=C:\TDM-GCC-64\bin"
set "BUILDDIR=C:\Temp\LiveWallpaperBuild"
set "SFXMODULE=%~dp07zSD.sfx"

echo [0/6] Preparing local build folder ...
if not exist "%BUILDDIR%" mkdir "%BUILDDIR%" >nul 2>&1
if not exist "%SFXMODULE%" (
    echo       Missing SFX module: %SFXMODULE%
    goto fail
)
rem Temporary Defender exclusion: freshly built unsigned MinGW binaries are
rem otherwise blocked while the packer reads them. Removed again at the end.
powershell -NoProfile -Command "Add-MpPreference -ExclusionPath '%BUILDDIR%'" >nul 2>&1

echo [1/6] Building LiveWallpaper.exe ...
call build.bat
if errorlevel 1 goto fail

echo [2/6] Compiling setup resources ...
"%MINGW%\windres.exe" installer\setup.rc -O coff -o "%BUILDDIR%\setup_rc.o"
if errorlevel 1 goto fail

echo [3/6] Compiling setup wizard (setup_engine.exe) ...
"%MINGW%\g++.exe" -O2 -std=c++17 -municode -mwindows ^
  installer\setup.cpp "%BUILDDIR%\setup_rc.o" ^
  -o "%BUILDDIR%\setup_engine.exe" ^
  -lcomctl32 -lshlwapi -lole32 -luuid -lshell32 -luser32 -lgdi32 -lkernel32
if errorlevel 1 goto fail

echo [4/6] Staging payload and building 7z archive ...
echo [5/6] Creating self-extracting LiveWallpaper_Setup.exe ...
powershell -NoProfile -ExecutionPolicy Bypass -File tools\build_sfx.ps1 ^
  -Root "%CD%" ^
  -BuildDir "%BUILDDIR%" ^
  -Module "%SFXMODULE%" ^
  -Output "%CD%\LiveWallpaper_Setup.exe"
if errorlevel 1 goto fail

echo [6/6] Verifying output ...
if not exist "%CD%\LiveWallpaper_Setup.exe" goto fail

powershell -NoProfile -Command "Remove-MpPreference -ExclusionPath '%BUILDDIR%'" >nul 2>&1
echo.
echo BUILD OK -^> LiveWallpaper_Setup.exe
popd
endlocal
exit /b 0

:fail
echo.
echo BUILD INSTALLER FAILED
powershell -NoProfile -Command "Remove-MpPreference -ExclusionPath '%BUILDDIR%'" >nul 2>&1
popd
endlocal
exit /b 1
