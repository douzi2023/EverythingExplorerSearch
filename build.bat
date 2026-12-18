@echo off
setlocal

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VS_INSTALL="
if exist "%VSWHERE%" (
    for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
        set "VS_INSTALL=%%i"
    )
)

if defined VS_INSTALL (
    if exist "%VS_INSTALL%\VC\Auxiliary\Build\vcvars64.bat" (
        call "%VS_INSTALL%\VC\Auxiliary\Build\vcvars64.bat"
        if errorlevel 1 exit /b 1
    )
    set "CMAKE_BIN=%VS_INSTALL%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin"
    set "NINJA_BIN=%VS_INSTALL%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja"
    if exist "%CMAKE_BIN%\cmake.exe" set "PATH=%CMAKE_BIN%;%PATH%"
    if exist "%NINJA_BIN%\ninja.exe" set "PATH=%NINJA_BIN%;%PATH%"
) else (
    where cl.exe >nul 2>nul
    if errorlevel 1 (
        echo [ERROR] Could not locate Visual Studio C++ toolchain via vswhere.exe or PATH.
        exit /b 1
    )
)

cd /d "%~dp0"
if exist build\CMakeCache.txt del /q build\CMakeCache.txt
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
if errorlevel 1 exit /b 1

cmake --build build
if errorlevel 1 exit /b 1

echo.
echo [SUCCESS] Build output:
echo   %~dp0build\EverythingExplorerSearch.dll
echo   %~dp0build\EverythingSearchLoader.exe
