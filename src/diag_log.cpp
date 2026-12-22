// diag_log.cpp — Error-only diagnostics logger, RtlGetVersion gate, and zero-process Circuit Breaker
// Zero disk I/O during healthy operation; privacy-safe basename+RVA exception reporting.

#include "diag_log.h"
#include "common.h"

#include <cstdio>
#include <cwchar>

namespace {

constexpr DWORD kMaxLogBytes = 256 * 1024; // 256 KB auto-rotation
constexpr ULONGLONG kCrashWindowMs = 30000ULL;

SRWLOCK g_logLock = SRWLOCK_INIT;

using FnRtlGetVersion = LONG(WINAPI*)(OSVERSIONINFOEXW*);

BOOL CALLBACK CountMonitorProc(HMONITOR, HDC, LPRECT, LPARAM lp) {
    auto* count = reinterpret_cast<int*>(lp);
    (*count)++;
    return TRUE;
}

int GetMonitorCountSafe() {
    int count = 0;
    EnumDisplayMonitors(nullptr, nullptr, CountMonitorProc, reinterpret_cast<LPARAM>(&count));
    return count > 0 ? count : 1;
}

UINT GetPrimaryDpiSafe() {
    UINT dpi = GetDpiForSystem();
    return dpi > 0 ? dpi : 96;
}

bool ReadRegDword(HKEY root, LPCWSTR subKey, LPCWSTR valueName, DWORD* outVal) {
    DWORD val = 0;
    DWORD cb = sizeof(val);
    if (RegGetValueW(root, subKey, valueName, RRF_RT_REG_DWORD, nullptr, &val, &cb) == ERROR_SUCCESS) {
        if (outVal) *outVal = val;
        return true;
    }
    return false;
}

bool ReadRegQword(HKEY root, LPCWSTR subKey, LPCWSTR valueName, ULONGLONG* outVal) {
    ULONGLONG val = 0;
    DWORD cb = sizeof(val);
    if (RegGetValueW(root, subKey, valueName, RRF_RT_REG_QWORD, nullptr, &val, &cb) == ERROR_SUCCESS) {
        if (outVal) *outVal = val;
        return true;
    }
    return false;
}

void WriteRegDword(HKEY root, LPCWSTR subKey, LPCWSTR valueName, DWORD val) {
    HKEY hKey = nullptr;
    if (RegCreateKeyExW(root, subKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(hKey, valueName, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));
        RegCloseKey(hKey);
    }
}

void WriteRegQword(HKEY root, LPCWSTR subKey, LPCWSTR valueName, ULONGLONG val) {
    HKEY hKey = nullptr;
    if (RegCreateKeyExW(root, subKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(hKey, valueName, 0, REG_QWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));
        RegCloseKey(hKey);
    }
}

void WriteRegString(HKEY root, LPCWSTR subKey, LPCWSTR valueName, LPCWSTR val) {
    if (!val) return;
    HKEY hKey = nullptr;
    if (RegCreateKeyExW(root, subKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
        DWORD bytes = static_cast<DWORD>((wcslen(val) + 1) * sizeof(wchar_t));
        RegSetValueExW(hKey, valueName, 0, REG_SZ, reinterpret_cast<const BYTE*>(val), bytes);
        RegCloseKey(hKey);
    }
}

void DeleteRegVal(HKEY root, LPCWSTR subKey, LPCWSTR valueName) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(root, subKey, 0, KEY_SET_VALUE, &hKey) == ERROR_SUCCESS) {
        RegDeleteValueW(hKey, valueName);
        RegCloseKey(hKey);
    }
}

void RotateIfTooLargeLocked(const std::wstring& logPath) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(logPath.c_str(), GetFileExInfoStandard, &fad)) {
        return;
    }
    ULONGLONG size = (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    if (size >= kMaxLogBytes) {
        std::wstring oldPath = logPath + L".old";
        MoveFileExW(logPath.c_str(), oldPath.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
}

const wchar_t* StripToBasename(const wchar_t* fullPath) {
    if (!fullPath) return L"unknown";
    const wchar_t* base = fullPath;
    for (const wchar_t* p = fullPath; *p; ++p) {
        if (*p == L'\\' || *p == L'/') base = p + 1;
    }
    return *base ? base : L"unknown";
}

} // namespace

WinBuildInfo GetWindowsBuildInfo() {
    WinBuildInfo info{};
    HMODULE hNt = GetModuleHandleW(L"ntdll.dll");
    if (hNt) {
        auto fn = reinterpret_cast<FnRtlGetVersion>(GetProcAddress(hNt, "RtlGetVersion"));
        if (fn) {
            OSVERSIONINFOEXW osv{};
            osv.dwOSVersionInfoSize = sizeof(osv);
            if (fn(&osv) == 0) {
                info.major = osv.dwMajorVersion;
                info.minor = osv.dwMinorVersion;
                info.build = osv.dwBuildNumber;
            }
        }
    }
    DWORD ubr = 0;
    if (ReadRegDword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"UBR", &ubr)) {
        info.ubr = ubr;
    }
    return info;
}

bool IsSupportedWindows11(WinBuildInfo* outInfo) {
    WinBuildInfo info = GetWindowsBuildInfo();
    if (outInfo) *outInfo = info;
    return (info.major >= 10 && info.build >= 22000);
}

std::wstring GetSweetsightLocalDir(bool createIfMissing) {
    wchar_t base[MAX_PATH]{};
    std::wstring dir;
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        dir = std::wstring(base, n) + L"\\Sweetsight";
    } else {
        DWORD t = GetTempPathW(MAX_PATH, base);
        if (t > 0 && t < MAX_PATH) {
            dir = std::wstring(base, t);
            if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') dir.push_back(L'\\');
            dir += L"Sweetsight";
        }
    }
    if (createIfMissing && !dir.empty()) {
        CreateDirectoryW(dir.c_str(), nullptr);
    }
    return dir;
}

void LogDiagEvent(const wchar_t* level, const wchar_t* component, const wchar_t* detail) {
    std::wstring dir = GetSweetsightLocalDir(true);
    if (dir.empty()) return;
    std::wstring logPath = dir + L"\\sweetsight.log";

    SYSTEMTIME st{};
    GetLocalTime(&st);
    WinBuildInfo wb = GetWindowsBuildInfo();
    int monCount = GetMonitorCountSafe();
    UINT dpi = GetPrimaryDpiSafe();

    wchar_t line[1024]{};
    _snwprintf_s(
        line, _TRUNCATE,
        L"%04u-%02u-%02u %02u:%02u:%02u.%03u v%s Win=%lu.%lu.%lu.%lu PID=%lu TID=%lu Mon=%d DPI=%u [%s] [%s] %s\r\n",
        st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
        kSweetsightVersion,
        wb.major, wb.minor, wb.build, wb.ubr,
        GetCurrentProcessId(), GetCurrentThreadId(),
        monCount, dpi,
        level ? level : L"INFO",
        component ? component : L"Core",
        detail ? detail : L"");

    int utf8Len = WideCharToMultiByte(CP_UTF8, 0, line, -1, nullptr, 0, nullptr, nullptr);
    if (utf8Len <= 1) return;
    std::string utf8(static_cast<size_t>(utf8Len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8.data(), utf8Len - 1, nullptr, nullptr);

    AcquireSRWLockExclusive(&g_logLock);
    RotateIfTooLargeLocked(logPath);
    HANDLE hf = CreateFileW(
        logPath.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hf != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(hf, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
        CloseHandle(hf);
    }
    ReleaseSRWLockExclusive(&g_logLock);
}

void LogSehException(const wchar_t* component, const wchar_t* site, DWORD excCode, void* excAddr) {
    wchar_t modNameBuf[MAX_PATH]{};
    const wchar_t* modBase = L"unknown";
    uintptr_t rva = 0;

    if (excAddr) {
        HMODULE hMod = nullptr;
        if (GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(excAddr),
                &hMod) && hMod) {
            rva = reinterpret_cast<uintptr_t>(excAddr) - reinterpret_cast<uintptr_t>(hMod);
            if (GetModuleFileNameW(hMod, modNameBuf, MAX_PATH) > 0) {
                modBase = StripToBasename(modNameBuf);
            }
        }
    }

    wchar_t detail[512]{};
    _snwprintf_s(
        detail, _TRUNCATE,
        L"SEH exception at %s code=0x%08lX module=%s+0x%llX",
        site ? site : L"unknown",
        excCode,
        modBase,
        static_cast<unsigned long long>(rva));
    LogDiagEvent(L"ERROR", component, detail);
}

bool CircuitBreaker_IsSafeMode() {
    DWORD val = 0;
    return ReadRegDword(HKEY_CURRENT_USER, kSweetsightRegKey, L"SafeMode", &val) && val != 0;
}

bool CircuitBreaker_IsExplorerDisabled() {
    DWORD val = 0;
    return ReadRegDword(HKEY_CURRENT_USER, kSweetsightRegKey, L"DisableExplorer", &val) && val != 0;
}

bool CircuitBreaker_IsTaskbarDisabled() {
    DWORD val = 0;
    return ReadRegDword(HKEY_CURRENT_USER, kSweetsightRegKey, L"DisableTaskbar", &val) && val != 0;
}

void CircuitBreaker_SetExplorerDisabled(const wchar_t* reason) {
    WriteRegDword(HKEY_CURRENT_USER, kSweetsightRegKey, L"DisableExplorer", 1);
    if (reason && *reason) {
        WriteRegString(HKEY_CURRENT_USER, kSweetsightRegKey, L"ExplorerDisableReason", reason);
    }
}

CircuitState CircuitBreaker_CheckAndArm() {
    if (CircuitBreaker_IsSafeMode()) {
        return CircuitState::SafeModeActive;
    }

    DWORD pending = 0;
    DWORD rapidCount = 0;
    ULONGLONG lastTick = 0;
    ReadRegDword(HKEY_CURRENT_USER, kSweetsightRegKey, L"PendingHealth", &pending);
    ReadRegDword(HKEY_CURRENT_USER, kSweetsightRegKey, L"RapidRetryCount", &rapidCount);
    ReadRegQword(HKEY_CURRENT_USER, kSweetsightRegKey, L"LastInjectTick", &lastTick);

    ULONGLONG now = GetTickCount64();

    // Reboot-safety: tick counter restarted since last launch
    if (now < lastTick) {
        pending = 0;
        rapidCount = 0;
    }

    if (pending == 1 && now >= lastTick && (now - lastTick) < kCrashWindowMs) {
        rapidCount++;
        if (rapidCount >= 2) {
            WinBuildInfo wb = GetWindowsBuildInfo();
            wchar_t buildStr[64]{};
            _snwprintf_s(buildStr, _TRUNCATE, L"%lu.%lu", wb.build, wb.ubr);

            WriteRegDword(HKEY_CURRENT_USER, kSweetsightRegKey, L"SafeMode", 1);
            WriteRegDword(HKEY_CURRENT_USER, kSweetsightRegKey, L"RapidRetryCount", rapidCount);
            WriteRegString(HKEY_CURRENT_USER, kSweetsightRegKey, L"SafeModeBuild", buildStr);
            WriteRegString(HKEY_CURRENT_USER, kSweetsightRegKey, L"SafeModeReason", L"CrashLoopDetected");
            LogDiagEvent(L"ERROR", L"CircuitBreaker", L"Auto-entered SafeMode after 2 rapid failed startups within 30s");
            return CircuitState::TrippedNow;
        }
    } else if (pending == 0 || (now - lastTick) >= kCrashWindowMs) {
        rapidCount = 0;
    }

    WriteRegDword(HKEY_CURRENT_USER, kSweetsightRegKey, L"PendingHealth", 1);
    WriteRegQword(HKEY_CURRENT_USER, kSweetsightRegKey, L"LastInjectTick", now);
    WriteRegDword(HKEY_CURRENT_USER, kSweetsightRegKey, L"RapidRetryCount", rapidCount);
    return CircuitState::Ready;
}

void CircuitBreaker_MarkHealthy() {
    WriteRegDword(HKEY_CURRENT_USER, kSweetsightRegKey, L"PendingHealth", 0);
    WriteRegDword(HKEY_CURRENT_USER, kSweetsightRegKey, L"RapidRetryCount", 0);
}

void CircuitBreaker_Reset() {
    DeleteRegVal(HKEY_CURRENT_USER, kSweetsightRegKey, L"SafeMode");
    DeleteRegVal(HKEY_CURRENT_USER, kSweetsightRegKey, L"PendingHealth");
    DeleteRegVal(HKEY_CURRENT_USER, kSweetsightRegKey, L"RapidRetryCount");
    DeleteRegVal(HKEY_CURRENT_USER, kSweetsightRegKey, L"DisableExplorer");
    DeleteRegVal(HKEY_CURRENT_USER, kSweetsightRegKey, L"DisableTaskbar");
    DeleteRegVal(HKEY_CURRENT_USER, kSweetsightRegKey, L"SafeModeReason");
    DeleteRegVal(HKEY_CURRENT_USER, kSweetsightRegKey, L"ExplorerDisableReason");
    DeleteRegVal(HKEY_CURRENT_USER, kSweetsightRegKey, L"SafeModeBuild");
    DeleteRegVal(HKEY_CURRENT_USER, kSweetsightRegKey, L"LastInjectTick");
}
