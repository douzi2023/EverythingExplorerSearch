@echo off
setlocal EnableExtensions

:: 1. Require Administrator privileges (needed for Program Files + HKLM Shell Extension registration)
net session >nul 2>&1
if errorlevel 1 (
    echo [ERROR] Please run install_autoload.bat as Administrator.
    exit /b 1
)

set "SRC_DLL=%~dp0EverythingExplorerSearch.dll"
set "SRC_EXE=%~dp0EverythingSearchLoader.exe"
if not exist "%SRC_DLL%" (
    set "SRC_DLL=%~dp0build\EverythingExplorerSearch.dll"
    set "SRC_EXE=%~dp0build\EverythingSearchLoader.exe"
)

set "DST_DIR=%ProgramFiles%\EverythingExplorerSearch"
set "DST_DLL=%DST_DIR%\EverythingExplorerSearch.dll"
set "DST_EXE=%DST_DIR%\EverythingSearchLoader.exe"

if not exist "%SRC_DLL%" (
    echo [ERROR] DLL not found in current folder or build\.
    echo Download a Release archive or run build.bat first.
    exit /b 1
)

:: 2. Deploy to protected Program Files directory (rename locked old DLL if currently loaded)
if not exist "%DST_DIR%" mkdir "%DST_DIR%"
if exist "%DST_DLL%" (
    del /f /q "%DST_DLL%" >nul 2>&1
    if exist "%DST_DLL%" (
        set "STAMP=%RANDOM%%RANDOM%"
        ren "%DST_DLL%" "EverythingExplorerSearch.dll.old.%STAMP%" >nul 2>&1
    )
)
copy /y "%SRC_DLL%" "%DST_DLL%" >nul
if errorlevel 1 (
    echo [ERROR] Failed to copy DLL to %DST_DLL%
    exit /b 1
)
if exist "%SRC_EXE%" (
    copy /y "%SRC_EXE%" "%DST_EXE%" >nul
)

:: 3. Register ShellFolder + Explorer native ShellIconOverlayIdentifier autoload (zero overlay slots used)
regsvr32 /s "%DST_DLL%"
if errorlevel 1 (
    echo [ERROR] regsvr32 failed for %DST_DLL%
    exit /b 1
)

echo.
echo [OK] Installed and registered EverythingExplorerSearch with native Explorer auto-load!
echo      Install path   : %DST_DLL%
echo      Autoload CLSID : {E5E7A1B2-4F90-4C6D-9B21-8A4C6F1E2D31}
echo.
echo No background loader process is needed anymore.
if /i "%~1"=="--restart-explorer" (
    echo Restarting explorer.exe...
    taskkill /f /im explorer.exe >nul 2>&1
    start explorer.exe
    echo [OK] explorer.exe restarted.
) else (
    echo Restart explorer.exe, or run "install_autoload.bat --restart-explorer" to activate now.
)
exit /b 0
