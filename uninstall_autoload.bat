@echo off
setlocal EnableExtensions

net session >nul 2>&1
if errorlevel 1 (
    echo [ERROR] Please run uninstall_autoload.bat as Administrator.
    exit /b 1
)

set "DST_DIR=%ProgramFiles%\EverythingExplorerSearch"
set "DST_DLL=%DST_DIR%\EverythingExplorerSearch.dll"

if exist "%DST_DLL%" (
    regsvr32 /u /s "%DST_DLL%"
    if errorlevel 1 (
        echo [ERROR] regsvr32 /u failed.
        exit /b 1
    )
) else (
    reg delete "HKLM\Software\Classes\CLSID\{E5E7A1B2-4F90-4C6D-9B21-8A4C6F1E2D30}" /f >nul 2>&1
    reg delete "HKLM\Software\Classes\CLSID\{E5E7A1B2-4F90-4C6D-9B21-8A4C6F1E2D31}" /f >nul 2>&1
    reg delete "HKLM\Software\Microsoft\Windows\CurrentVersion\Explorer\ShellIconOverlayIdentifiers\  EverythingExplorerSearch" /f >nul 2>&1
    reg delete "HKLM\Software\Microsoft\Windows\CurrentVersion\Explorer\Browser Helper Objects\{E5E7A1B2-4F90-4C6D-9B21-8A4C6F1E2D31}" /f >nul 2>&1
    reg delete "HKCU\Software\Classes\CLSID\{E5E7A1B2-4F90-4C6D-9B21-8A4C6F1E2D30}" /f >nul 2>&1
)

echo [OK] Unregistered EverythingExplorerSearch ShellFolder and Explorer auto-load.
echo Note: Restart explorer.exe to unload the DLL, then you may delete "%DST_DIR%".
exit /b 0
