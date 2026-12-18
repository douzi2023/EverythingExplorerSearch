@echo off
setlocal
set "DLL=%~dp0EverythingExplorerSearch.dll"
if not exist "%DLL%" set "DLL=%~dp0build\EverythingExplorerSearch.dll"
if not exist "%DLL%" (
    echo [ERROR] DLL not found in current folder or build\.
    echo Download a Release archive or run build.bat first.
    exit /b 1
)
regsvr32 /s "%DLL%"
if errorlevel 1 (
    echo [ERROR] regsvr32 failed.
    exit /b 1
)
echo [OK] Registered EverythingExplorerSearch.dll (HKCU; also HKLM if installed under Program Files/SystemRoot with admin rights).
