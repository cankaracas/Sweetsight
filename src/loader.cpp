// sweetsight_loader.exe — One-shot silent launcher & native installer for Sweetsight v2.0
// Injects Sweetsight.dll into explorer.exe via Windows.UI.Xaml.dll::InitializeXamlDiagnosticsEx
// and immediately exits (0 persistent background processes).
//
// CLI flags:
//   (none)             Silent attach/apply (respects SafeMode, Left Shift bypass, Win11 gate)
//   --install          Register zero-delay logon startup & activate immediately
//   --uninstall        Restore Windows defaults, remove tasks/registry/%LOCALAPPDATA%\Sweetsight
//   --reset-safemode   Clear Circuit Breaker SafeMode & per-module fault flags
//   --status           Check runtime state (exit code below)
//   --refresh          Re-apply taskbar & File Explorer glass
//   --restore          Temporarily restore default Windows appearance
//   --reveal           Force-reveal hidden taskbar
//   --dump             Write diagnostics to %LOCALAPPDATA%\Sweetsight\dump.txt
//
// Exit codes:
//   0   Success / Active
//   1   Not active (--status)
//   2   explorer.exe not found
//   3   Windows.UI.Xaml.dll load failed
//   4   InitializeXamlDiagnosticsEx not found
//   6   Sweetsight.dll missing next to sweetsight_loader.exe
//   10  Legacy TransparentTaskbar active
//   20  Circuit Breaker SafeMode active (injection blocked)
//   21  Windows Safe Mode detected (skipped)
//   22  Left Shift emergency bypass held (skipped)
//   23  Unsupported Windows version (requires Windows 11 Build >= 22000)

#include <windows.h>
#include <tlhelp32.h>
#include <xamlom.h>
#include <string>
#include "common.h"
#include "diag_log.h"

namespace {

using FnInitializeXamlDiagnosticsEx = HRESULT(WINAPI*)(
    LPCWSTR endPointName,
    DWORD pid,
    LPCWSTR wszDllXamlDiagnostics,
    LPCWSTR wszTAPDllName,
    CLSID tapClsid,
    LPCWSTR wszInitializationData);

constexpr LPCWSTR kTaskName       = L"SweetsightAutoLoad";
constexpr LPCWSTR kLegacyTaskName = L"TransparentTaskbarAutoLoad";
constexpr LPCWSTR kRunKeyPath     = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr LPCWSTR kSerializePath  = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Serialize";

std::wstring GetSelfExePath() {
    wchar_t exePath[MAX_PATH]{};
    DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    return std::wstring(exePath, len);
}

std::wstring GetDirFromPath(const std::wstring& fullPath) {
    size_t pos = fullPath.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return fullPath;
    return fullPath.substr(0, pos);
}

std::wstring GetSiblingDllPath() {
    return GetDirFromPath(GetSelfExePath()) + L"\\Sweetsight.dll";
}

std::wstring XmlEscape(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t ch : s) {
        switch (ch) {
        case L'&':  out += L"&amp;";  break;
        case L'<':  out += L"&lt;";   break;
        case L'>':  out += L"&gt;";   break;
        case L'"':  out += L"&quot;"; break;
        case L'\'': out += L"&apos;"; break;
        default:    out.push_back(ch); break;
        }
    }
    return out;
}

DWORD RunHiddenProcessWait(std::wstring cmdLine, DWORD timeoutMs = 15000) {
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmdLine.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return static_cast<DWORD>(-1);
    }
    WaitForSingleObject(pi.hProcess, timeoutMs);
    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return exitCode;
}

void DeleteScheduledTask(LPCWSTR taskName) {
    std::wstring cmd = L"schtasks.exe /Delete /TN \"";
    cmd += taskName;
    cmd += L"\" /F";
    RunHiddenProcessWait(cmd);
}

void SetRegDwordValue(HKEY root, LPCWSTR subKey, LPCWSTR name, DWORD val) {
    HKEY hKey = nullptr;
    if (RegCreateKeyExW(root, subKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(hKey, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));
        RegCloseKey(hKey);
    }
}

void SetRegStringValue(HKEY root, LPCWSTR subKey, LPCWSTR name, const std::wstring& val) {
    HKEY hKey = nullptr;
    if (RegCreateKeyExW(root, subKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
        DWORD bytes = static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t));
        RegSetValueExW(hKey, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(val.c_str()), bytes);
        RegCloseKey(hKey);
    }
}

void DeleteRegValueSafe(HKEY root, LPCWSTR subKey, LPCWSTR name) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(root, subKey, 0, KEY_SET_VALUE, &hKey) == ERROR_SUCCESS) {
        RegDeleteValueW(hKey, name);
        RegCloseKey(hKey);
    }
}

std::wstring GetCurrentDomainUser() {
    wchar_t domain[256]{};
    wchar_t user[256]{};
    DWORD dLen = GetEnvironmentVariableW(L"USERDOMAIN", domain, ARRAYSIZE(domain));
    DWORD uLen = GetEnvironmentVariableW(L"USERNAME", user, ARRAYSIZE(user));
    if (uLen > 0 && dLen > 0) {
        return std::wstring(domain, dLen) + L"\\" + std::wstring(user, uLen);
    }
    if (uLen > 0) {
        return std::wstring(user, uLen);
    }
    return L"";
}

bool WriteUtf16LeFile(const std::wstring& path, const std::wstring& content) {
    HANDLE hf = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;
    WORD bom = 0xFEFF;
    DWORD written = 0;
    BOOL ok = WriteFile(hf, &bom, sizeof(bom), &written, nullptr);
    if (ok && !content.empty()) {
        ok = WriteFile(hf, content.data(), static_cast<DWORD>(content.size() * sizeof(wchar_t)), &written, nullptr);
    }
    CloseHandle(hf);
    return ok != FALSE;
}

bool RegisterLogonScheduledTask(const std::wstring& exePath, const std::wstring& exeDir) {
    std::wstring userId = GetCurrentDomainUser();
    std::wstring escExe = XmlEscape(exePath);
    std::wstring escDir = XmlEscape(exeDir);
    std::wstring escUser = XmlEscape(userId);

    auto buildXml = [&](bool includeEventTrigger) -> std::wstring {
        std::wstring xml =
            L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
            L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
            L"  <Triggers>\r\n"
            L"    <LogonTrigger>\r\n"
            L"      <Enabled>true</Enabled>\r\n"
            L"      <Delay>PT0S</Delay>\r\n";
        if (!escUser.empty()) {
            xml += L"      <UserId>" + escUser + L"</UserId>\r\n";
        }
        xml += L"    </LogonTrigger>\r\n";
        if (includeEventTrigger) {
            xml +=
                L"    <EventTrigger>\r\n"
                L"      <Enabled>true</Enabled>\r\n"
                L"      <Subscription>&lt;QueryList&gt;&lt;Query Id=&quot;0&quot; Path=&quot;Application&quot;&gt;"
                L"&lt;Select Path=&quot;Application&quot;&gt;*[System[Provider[@Name=&apos;Microsoft-Windows-Winlogon&apos;] "
                L"and (EventID=1002)]]&lt;/Select&gt;&lt;/Query&gt;&lt;/QueryList&gt;</Subscription>\r\n"
                L"    </EventTrigger>\r\n";
        }
        xml +=
            L"  </Triggers>\r\n"
            L"  <Settings>\r\n"
            L"    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\r\n"
            L"    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\r\n"
            L"    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\r\n"
            L"    <StartWhenAvailable>true</StartWhenAvailable>\r\n"
            L"    <ExecutionTimeLimit>PT1M</ExecutionTimeLimit>\r\n"
            L"    <Priority>4</Priority>\r\n"
            L"  </Settings>\r\n"
            L"  <Actions Context=\"Author\">\r\n"
            L"    <Exec>\r\n"
            L"      <Command>" + escExe + L"</Command>\r\n"
            L"      <WorkingDirectory>" + escDir + L"</WorkingDirectory>\r\n"
            L"    </Exec>\r\n"
            L"  </Actions>\r\n"
            L"</Task>\r\n";
        return xml;
    };

    wchar_t tempDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tempDir);
    std::wstring xmlPath = std::wstring(tempDir) + L"sweetsight_task_" + std::to_wstring(GetCurrentProcessId()) + L".xml";

    auto tryCreate = [&](bool withEvent) -> bool {
        if (!WriteUtf16LeFile(xmlPath, buildXml(withEvent))) return false;
        std::wstring cmd = L"schtasks.exe /Create /TN \"";
        cmd += kTaskName;
        cmd += L"\" /XML \"";
        cmd += xmlPath;
        cmd += L"\" /F";
        DWORD code = RunHiddenProcessWait(cmd);
        return code == 0;
    };

    bool ok = tryCreate(true);
    if (!ok) {
        ok = tryCreate(false);
    }
    DeleteFileW(xmlPath.c_str());
    return ok;
}

void CleanupLocalDataDir() {
    std::wstring dir = GetSweetsightLocalDir(false);
    if (dir.empty()) return;

    DeleteFileW((dir + L"\\dump.txt").c_str());
    DeleteFileW((dir + L"\\sweetsight.log").c_str());
    DeleteFileW((dir + L"\\sweetsight.log.old").c_str());

    WIN32_FIND_DATAW fd{};
    std::wstring pattern = dir + L"\\explorer_dump_*.txt";
    HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            DeleteFileW((dir + L"\\" + fd.cFileName).c_str());
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }
    RemoveDirectoryW(dir.c_str());
}

void RegisterStartupEntries(const std::wstring& exePath, const std::wstring& exeDir) {
    // Clean up legacy TransparentTaskbar startup entries
    DeleteScheduledTask(kLegacyTaskName);
    DeleteRegValueSafe(HKEY_CURRENT_USER, kRunKeyPath, kLegacyTaskName);
    DeleteRegValueSafe(HKEY_CURRENT_USER, kRunKeyPath, L"!00_TransparentTaskbar");
    DeleteRegValueSafe(HKEY_CURRENT_USER, kRunKeyPath, kTaskName);

    // Zero-delay logon startup
    SetRegDwordValue(HKEY_CURRENT_USER, kSerializePath, L"StartupDelayInMSec", 0);
    SetRegDwordValue(HKEY_CURRENT_USER, kSerializePath, L"WaitForIdleState", 0);
    SetRegStringValue(HKEY_CURRENT_USER, kRunKeyPath, L"!00_Sweetsight", L"\"" + exePath + L"\"");

    RegisterLogonScheduledTask(exePath, exeDir);
}

DWORD FindExplorerPidInCurrentSession() {
    DWORD mySession = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &mySession);

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    DWORD foundPid = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"explorer.exe") == 0) {
                DWORD ses = 0;
                if (ProcessIdToSessionId(pe.th32ProcessID, &ses) && ses == mySession) {
                    foundPid = pe.th32ProcessID;
                    break;
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return foundPid;
}

bool SendControlCmd(HWND trayHwnd, UINT msg, SweetsightCmd cmd, DWORD_PTR* outResult = nullptr) {
    if (!trayHwnd) return false;
    DWORD_PTR res = 0;
    LRESULT ok = SendMessageTimeoutW(
        trayHwnd, msg, static_cast<WPARAM>(cmd), 0,
        SMTO_ABORTIFHUNG | SMTO_NORMAL, 2000, &res);
    if (outResult) *outResult = res;
    return ok != 0;
}

bool IsNamedEventSignaled(LPCWSTR name) {
    HANDLE h = OpenEventW(SYNCHRONIZE, FALSE, name);
    if (!h) return false;
    bool signaled = (WaitForSingleObject(h, 0) == WAIT_OBJECT_0);
    CloseHandle(h);
    return signaled;
}

bool SignalNamedEvent(LPCWSTR name) {
    HANDLE h = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
    if (!h) return false;
    BOOL ok = SetEvent(h);
    CloseHandle(h);
    return ok != FALSE;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR lpCmdLine, int) {
    std::wstring args = lpCmdLine ? lpCmdLine : L"";

    bool isRestore       = (args.find(L"--restore") != std::wstring::npos);
    bool isRefresh       = (args.find(L"--refresh") != std::wstring::npos);
    bool isDump          = (args.find(L"--dump") != std::wstring::npos);
    bool isStatus        = (args.find(L"--status") != std::wstring::npos);
    bool isReveal        = (args.find(L"--reveal") != std::wstring::npos);
    bool isInstall       = (args.find(L"--install") != std::wstring::npos);
    bool isUninstall     = (args.find(L"--uninstall") != std::wstring::npos);
    bool isResetSafeMode = (args.find(L"--reset-safemode") != std::wstring::npos);

    if (isResetSafeMode) {
        CircuitBreaker_Reset();
        return 0;
    }

    UINT cmdMsg = RegisterWindowMessageW(kSweetsightCmdMsgName);
    UINT legacyCmdMsg = RegisterWindowMessageW(kLegacyTaskbarCmdMsgName);
    HWND trayHwnd = FindWindowW(L"Shell_TrayWnd", nullptr);

    bool isDefaultAttach = (!isStatus && !isRestore && !isDump && !isReveal && !isRefresh && !isInstall && !isUninstall);
    HANDLE hSingleMutex = nullptr;
    if (isDefaultAttach || isInstall) {
        SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
        hSingleMutex = CreateMutexW(nullptr, TRUE, kLoaderMutex);
        if (hSingleMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            CloseHandle(hSingleMutex);
            for (int i = 0; i < 100; ++i) {
                if (IsNamedEventSignaled(kEvtAlive)) break;
                Sleep(50);
            }
            return 0;
        }
    }

    auto cleanupAndExit = [&](int code) {
        if (hSingleMutex) {
            ReleaseMutex(hSingleMutex);
            CloseHandle(hSingleMutex);
        }
        return code;
    };

    DWORD_PTR pingRes = 0;
    bool pingOk = trayHwnd ? SendControlCmd(trayHwnd, cmdMsg, SS_CMD_PING, &pingRes) : false;
    bool loadedCurrent = (pingOk && pingRes == static_cast<DWORD_PTR>(SS_PING_MAGIC)) || IsNamedEventSignaled(kEvtAlive);

    DWORD_PTR legacyPingRes = 0;
    bool legacyPingOk = (!loadedCurrent && trayHwnd) ? SendControlCmd(trayHwnd, legacyCmdMsg, SS_CMD_PING, &legacyPingRes) : false;
    bool loadedLegacy = (legacyPingOk && (legacyPingRes == static_cast<DWORD_PTR>(TB_PING_MAGIC_V1) ||
                                          legacyPingRes == static_cast<DWORD_PTR>(TB_PING_MAGIC_V3))) ||
                        IsNamedEventSignaled(kLegacyEvtAliveV3);

    if (isStatus) {
        if (loadedCurrent) return cleanupAndExit(0);
        if (loadedLegacy) return cleanupAndExit(10);
        if (CircuitBreaker_IsSafeMode()) return cleanupAndExit(20);
        return cleanupAndExit(1);
    }

    if (isUninstall) {
        if (loadedCurrent) {
            if (!SendControlCmd(trayHwnd, cmdMsg, SS_CMD_RESTORE)) {
                SignalNamedEvent(kEvtRestore);
            }
            Sleep(300);
        } else if (loadedLegacy) {
            SendControlCmd(trayHwnd, legacyCmdMsg, SS_CMD_RESTORE);
            SignalNamedEvent(L"Local\\TransparentTaskbar_Evt_Restore");
            Sleep(300);
        } else if (trayHwnd) {
            SetWindowRgn(trayHwnd, nullptr, TRUE);
        }

        DeleteScheduledTask(kTaskName);
        DeleteScheduledTask(kLegacyTaskName);
        DeleteRegValueSafe(HKEY_CURRENT_USER, kRunKeyPath, L"!00_Sweetsight");
        DeleteRegValueSafe(HKEY_CURRENT_USER, kRunKeyPath, kTaskName);
        DeleteRegValueSafe(HKEY_CURRENT_USER, kRunKeyPath, L"!00_TransparentTaskbar");
        DeleteRegValueSafe(HKEY_CURRENT_USER, kRunKeyPath, kLegacyTaskName);
        RegDeleteTreeW(HKEY_CURRENT_USER, kSweetsightRegKey);
        CleanupLocalDataDir();
        return cleanupAndExit(0);
    }

    if (isInstall) {
        CircuitBreaker_Reset();
        if (!IsSupportedWindows11()) {
            LogDiagEvent(L"ERROR", L"Loader", L"Windows 11 (Build >= 22000) required");
            return cleanupAndExit(23);
        }
        std::wstring dllCheck = GetSiblingDllPath();
        if (GetFileAttributesW(dllCheck.c_str()) == INVALID_FILE_ATTRIBUTES) {
            return cleanupAndExit(6);
        }
        std::wstring exePath = GetSelfExePath();
        RegisterStartupEntries(exePath, GetDirFromPath(exePath));
        // Fall through to attach / re-apply immediately
    }

    if (isRestore) {
        if (loadedCurrent) {
            if (!SendControlCmd(trayHwnd, cmdMsg, SS_CMD_RESTORE)) {
                SignalNamedEvent(kEvtRestore);
            }
        } else if (loadedLegacy) {
            SendControlCmd(trayHwnd, legacyCmdMsg, SS_CMD_RESTORE);
            SignalNamedEvent(L"Local\\TransparentTaskbar_Evt_Restore");
        } else if (trayHwnd) {
            SetWindowRgn(trayHwnd, nullptr, TRUE);
        }
        return cleanupAndExit(0);
    }

    if (loadedLegacy && !loadedCurrent) {
        return cleanupAndExit(10);
    }

    if (isDump && loadedCurrent) {
        if (!SendControlCmd(trayHwnd, cmdMsg, SS_CMD_DUMP)) {
            SignalNamedEvent(kEvtDump);
        }
        return cleanupAndExit(0);
    }

    if (isReveal && loadedCurrent) {
        if (!SendControlCmd(trayHwnd, cmdMsg, SS_CMD_REVEAL)) {
            SignalNamedEvent(kEvtReveal);
        }
        return cleanupAndExit(0);
    }

    if (loadedCurrent) {
        SweetsightCmd cmd = isRefresh ? SS_CMD_REFRESH : SS_CMD_APPLY;
        if (!SendControlCmd(trayHwnd, cmdMsg, cmd)) {
            SignalNamedEvent(isRefresh ? kEvtRefresh : kEvtApply);
        }
        return cleanupAndExit(0);
    }

    // Pre-injection safety gates (fresh explorer.exe only)
    if (GetSystemMetrics(SM_CLEANBOOT) != 0) {
        return cleanupAndExit(21);
    }
    if (!isInstall && (GetAsyncKeyState(VK_LSHIFT) & 0x8000) != 0) {
        return cleanupAndExit(22);
    }
    if (!IsSupportedWindows11()) {
        LogDiagEvent(L"ERROR", L"Loader", L"Windows 11 (Build >= 22000) required");
        return cleanupAndExit(23);
    }
    if (CircuitBreaker_CheckAndArm() != CircuitState::Ready) {
        return cleanupAndExit(20);
    }

    DWORD explorerPid = 0;
    if (trayHwnd) {
        GetWindowThreadProcessId(trayHwnd, &explorerPid);
    }
    if (!explorerPid) {
        for (int i = 0; i < 300; ++i) {
            explorerPid = FindExplorerPidInCurrentSession();
            if (explorerPid) break;
            if (IsNamedEventSignaled(kEvtAlive)) return cleanupAndExit(0);
            Sleep(50);
        }
    }
    if (!explorerPid) {
        return cleanupAndExit(2);
    }

    HMODULE hXaml = LoadLibraryW(L"Windows.UI.Xaml.dll");
    if (!hXaml) {
        return cleanupAndExit(3);
    }
    auto fnInitDiag = reinterpret_cast<FnInitializeXamlDiagnosticsEx>(
        GetProcAddress(hXaml, "InitializeXamlDiagnosticsEx"));
    if (!fnInitDiag) {
        FreeLibrary(hXaml);
        return cleanupAndExit(4);
    }

    std::wstring dllPath = GetSiblingDllPath();
    if (GetFileAttributesW(dllPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        FreeLibrary(hXaml);
        return cleanupAndExit(6);
    }

    // Two-phase retry:
    //  - Fast burst: 80 x 50ms (4s) — attaches within ~50ms of Taskbar XAML Island creation
    //  - Patient tail: 60 x 250ms (15s) — handles heavy boot/Windows Update loads
    HRESULT hr = E_FAIL;
    for (int attempt = 0; attempt < 140; ++attempt) {
        if (IsNamedEventSignaled(kEvtAlive)) {
            hr = S_OK;
            break;
        }
        for (int i = 1; i <= 8; ++i) {
            std::wstring endpoint = L"VisualDiagConnection" + std::to_wstring(i);
            hr = fnInitDiag(
                endpoint.c_str(),
                explorerPid,
                L"",
                dllPath.c_str(),
                CLSID_SweetsightTaskbarTap,
                L"");
            if (SUCCEEDED(hr)) break;
        }
        if (SUCCEEDED(hr)) break;
        Sleep(attempt < 80 ? 50 : 250);
    }

    FreeLibrary(hXaml);

    if (FAILED(hr)) {
        wchar_t errBuf[96]{};
        _snwprintf_s(errBuf, _TRUNCATE, L"InitializeXamlDiagnosticsEx failed hr=0x%08lX", static_cast<unsigned long>(hr));
        LogDiagEvent(L"ERROR", L"Loader", errBuf);
        return cleanupAndExit(static_cast<int>(hr));
    }

    // Wait briefly for TaskbarController to signal kEvtAlive so --status is immediately 0
    for (int i = 0; i < 40; ++i) {
        if (IsNamedEventSignaled(kEvtAlive)) break;
        Sleep(50);
    }

    if (isDump) {
        Sleep(500);
        if (!SendControlCmd(trayHwnd, cmdMsg, SS_CMD_DUMP)) {
            SignalNamedEvent(kEvtDump);
        }
    }

    return cleanupAndExit(0);
}
