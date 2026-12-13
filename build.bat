@echo off
rem Double-clickable build. Requires Visual Studio 2022 or VS 2022 Build Tools
rem ("Desktop development with C++" / MSVC v143).
setlocal enabledelayedexpansion
cd /d "%~dp0"

rem --- Long path check: MSVC object file paths have a ~250 character limit ---
set "S=%CD%"
set LEN=0
:strlen_loop
if defined S (
  set "S=!S:~1!"
  set /a LEN+=1
  goto strlen_loop
)
if !LEN! GTR 90 (
  echo [ERROR] This folder's path is too long ^(!LEN! characters^):
  echo    %CD%
  echo MSVC aborts the build when an object file path exceeds 250 characters.
  echo Fix: copy the whole folder to a short path, e.g. C:\nbot
  echo and run build.bat THERE.
  pause
  exit /b 1
)

rem --- Find Visual Studio / Build Tools ---
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
  echo [ERROR] Visual Studio not found.
  echo Install: visualstudio.microsoft.com/downloads
  echo   - Visual Studio 2022 Community ^(IDE^) or
  echo   - Build Tools for Visual Studio 2022 ^(no IDE, smaller^)
  echo In the installer, select the "Desktop development with C++" workload.
  pause
  exit /b 1
)

set "VSDIR="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (
  echo [ERROR] The MSVC C++ compiler is not installed.
  echo Open the Visual Studio Installer, choose "Modify" -^> check "Desktop development with C++".
  pause
  exit /b 1
)
echo [i] Visual Studio: %VSDIR%

if not exist "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" (
  echo [ERROR] vcvars64.bat missing: the x64 compiler component is absent.
  pause
  exit /b 1
)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1

rem --- cmake and ninja: if not on PATH, use the one inside VS ---
rem NOTE: vcvars64.bat ADDS cmake to PATH, so "where cmake" succeeds.
rem The previous version left CM as the bare string "cmake" and checked "if not exist cmake"
rem which is always true, so the script aborted itself.
rem Fix: use the FULL PATH that where returns.
set "CM="
for /f "usebackq delims=" %%i in (`where cmake 2^>nul`) do if not defined CM set "CM=%%i"
if not defined CM set "CM=%VSDIR%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
set "NJ=%VSDIR%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
if not exist "%CM%" (
  echo [ERROR] cmake not found. Add the "C++ CMake tools for Windows" component in the VS installation.
  pause
  exit /b 1
)

echo [1/2] configure...
if exist "%NJ%" (
  "%CM%" -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_MAKE_PROGRAM="%NJ%"
) else (
  "%CM%" -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
)
if errorlevel 1 ( echo [ERROR] configure failed & pause & exit /b 1 )

echo [2/2] building...
"%CM%" --build build
if errorlevel 1 ( echo [ERROR] build failed - copy the lines above & pause & exit /b 1 )

echo.
echo OK: build\nbot.exe
echo OK: build\dummy_target.exe
echo Config files were also copied into build\.
echo.
pause
