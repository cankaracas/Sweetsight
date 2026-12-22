#pragma once

#include <windows.h>
#include <cstdint>
#include <string>

struct WinBuildInfo {
    DWORD major{0};
    DWORD minor{0};
    DWORD build{0};
    DWORD ubr{0};
};

// Windows 11 build detection via ntdll!RtlGetVersion + CurrentVersion\UBR
WinBuildInfo GetWindowsBuildInfo();
bool IsSupportedWindows11(WinBuildInfo* outInfo = nullptr);

// Local data directory (%LOCALAPPDATA%\Sweetsight).
// Only creates the directory when createIfMissing is true.
std::wstring GetSweetsightLocalDir(bool createIfMissing);

// Zero-cost error-only diagnostics logger (%LOCALAPPDATA%\Sweetsight\sweetsight.log).
// Never opens or creates the log file during healthy operation. Auto-rotates at 256 KB.
void LogDiagEvent(const wchar_t* level, const wchar_t* component, const wchar_t* detail);
void LogSehException(const wchar_t* component, const wchar_t* site, DWORD excCode, void* excAddr);

// Zero-process registry-backed Circuit Breaker (HKCU\Software\Sweetsight)
enum class CircuitState {
    Ready,
    SafeModeActive,
    TrippedNow,
};

bool CircuitBreaker_IsSafeMode();
bool CircuitBreaker_IsExplorerDisabled();
bool CircuitBreaker_IsTaskbarDisabled();
void CircuitBreaker_SetExplorerDisabled(const wchar_t* reason);
CircuitState CircuitBreaker_CheckAndArm();
void CircuitBreaker_MarkHealthy();
void CircuitBreaker_Reset();
