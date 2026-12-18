@echo off
setlocal
set "DLL=%~dp0EverythingExplorerSearch.dll"
if not exist "%DLL%" set "DLL=%~dp0build\EverythingExplorerSearch.dll"
if not exist "%DLL%" (
    echo [ERROR] DLL not found in current folder or build\.
    exit /b 1
)
regsvr32 /u /s "%DLL%"
if errorlevel 1 (
    echo [ERROR] regsvr32 /u failed. If HKLM registration exists, run this script as Administrator.
    exit /b 1
)
echo [OK] Unregistered EverythingExplorerSearch.dll.
echo Note: If already injected into explorer.exe, restart explorer.exe to unload the DLL.
