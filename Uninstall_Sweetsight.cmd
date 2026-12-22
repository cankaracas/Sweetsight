@echo off
setlocal
set "ROOT=%~dp0"
set "QUIET=0"
if /I "%~1"=="--quiet" set "QUIET=1"

set "LOADER="
if exist "%ROOT%sweetsight_loader.exe" set "LOADER=%ROOT%sweetsight_loader.exe"
if not defined LOADER if exist "%ROOT%bin\sweetsight_loader.exe" set "LOADER=%ROOT%bin\sweetsight_loader.exe"

if not defined LOADER (
    echo [Sweetsight] ERROR: sweetsight_loader.exe not found.
    if "%QUIET%"=="0" pause
    exit /b 6
)

"%LOADER%" --uninstall
set "EC=%ERRORLEVEL%"

if "%EC%"=="0" (
    echo [Sweetsight] Uninstalled cleanly. Default Windows 11 Taskbar and File Explorer restored.
) else (
    echo [Sweetsight] WARNING: Uninstall exited with code %EC%.
)

if "%QUIET%"=="0" pause
exit /b %EC%
