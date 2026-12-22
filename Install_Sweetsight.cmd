@echo off
setlocal
set "ROOT=%~dp0"
set "QUIET=0"
if /I "%~1"=="--quiet" set "QUIET=1"

set "LOADER="
if exist "%ROOT%sweetsight_loader.exe" set "LOADER=%ROOT%sweetsight_loader.exe"
if not defined LOADER if exist "%ROOT%bin\sweetsight_loader.exe" set "LOADER=%ROOT%bin\sweetsight_loader.exe"

if not defined LOADER (
    if exist "%ROOT%build.ps1" (
        echo [Sweetsight] Binaries not found. Building from source...
        powershell -NoProfile -ExecutionPolicy Bypass -File "%ROOT%build.ps1"
        if errorlevel 1 (
            echo [Sweetsight] Build failed.
            if "%QUIET%"=="0" pause
            exit /b 1
        )
        if exist "%ROOT%bin\sweetsight_loader.exe" set "LOADER=%ROOT%bin\sweetsight_loader.exe"
    )
)

if not defined LOADER (
    echo [Sweetsight] ERROR: sweetsight_loader.exe not found.
    if "%QUIET%"=="0" pause
    exit /b 6
)

"%LOADER%" --install
set "EC=%ERRORLEVEL%"

if "%EC%"=="0" (
    echo [Sweetsight] Installed and activated successfully! ^(0 persistent background .exe^)
) else if "%EC%"=="20" (
    echo [Sweetsight] Circuit Breaker SafeMode is active. Run: "%LOADER%" --reset-safemode
) else if "%EC%"=="21" (
    echo [Sweetsight] Skipped: Windows Safe Mode detected.
) else if "%EC%"=="23" (
    echo [Sweetsight] ERROR: Sweetsight requires Windows 11 ^(Build 22000 or newer^).
) else (
    echo [Sweetsight] WARNING: sweetsight_loader.exe exited with code %EC%.
)

if "%QUIET%"=="0" pause
exit /b %EC%
