@echo off
setlocal
set "DLL=%~dp0build\EverythingExplorerSearch.dll"
if exist "%DLL%" (
    regsvr32 /u /s "%DLL%"
)
echo [OK] Unregistered EverythingExplorerSearch.dll from HKCU.
echo Note: If already injected into explorer.exe, restart explorer.exe to unload the DLL.
