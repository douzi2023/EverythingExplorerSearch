@echo off
setlocal
set "DLL=%~dp0build\EverythingExplorerSearch.dll"
if not exist "%DLL%" (
    echo [ERROR] DLL not found: %DLL%
    echo Run build.bat first.
    exit /b 1
)
regsvr32 /s "%DLL%"
if errorlevel 1 (
    echo [ERROR] regsvr32 failed.
    exit /b 1
)
echo [OK] Registered EverythingExplorerSearch.dll under HKCU (no admin required).
