@echo off
rem Build MidKey.exe + MidKeyTests.exe with Visual Studio 2022 (MSVC x64).
setlocal
cd /d "%~dp0"

set "BUILD_DIR=build"
set "DIST_DIR=dist"

where cmake >nul 2>nul
if errorlevel 1 (
  echo [!] cmake was not found in PATH.
  exit /b 1
)

cmake -S . -B "%BUILD_DIR%" -G "Visual Studio 17 2022" -A x64 || exit /b 1
cmake --build "%BUILD_DIR%" --config Release --parallel || exit /b 1
ctest --test-dir "%BUILD_DIR%" -C Release --output-on-failure || exit /b 1

if not exist "%DIST_DIR%" mkdir "%DIST_DIR%"
copy /Y "%BUILD_DIR%\Release\MidKey.exe" "%DIST_DIR%\MidKey.exe" >nul || exit /b 1
echo.
echo [OK] dist\MidKey.exe
for %%f in ("%DIST_DIR%\MidKey.exe") do echo      %%~nxf  %%~zf bytes
exit /b 0
