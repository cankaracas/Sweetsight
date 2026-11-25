// sweetsight_loader.exe — One-shot silent launcher for Sweetsight
// Injects Sweetsight.dll into explorer.exe via Windows.UI.Xaml.dll::InitializeXamlDiagnosticsEx
// and immediately exits (0 persistent background processes).

#include <windows.h>
#include <tlhelp32.h>
#include <xamlom.h>
#include <string>
#include "common.h"

namespace {

using FnInitializeXamlDiagnosticsEx = HRESULT(WINAPI*)(
    LPCWSTR endPointName,
    DWORD pid,
    LPCWSTR wszDllXamlDiagnostics,
    LPCWSTR wszTAPDllName,
    CLSID tapClsid,
    LPCWSTR wszInitializationData);

std::wstring GetSiblingDllPath() {
    wchar_t exePath[MAX_PATH]{};
    DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring path(exePath, len);
    size_t pos = path.find_last_of(L"\\/");
    if (pos != std::wstring::npos) {
        path.resize(pos + 1);
    }
    return path + L"Sweetsight.dll";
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

    bool isRestore = (args.find(L"--restore") != std::wstring::npos);
    bool isRefresh = (args.find(L"--refresh") != std::wstring::npos);
    bool isDump    = (args.find(L"--dump") != std::wstring::npos);
    bool isStatus  = (args.find(L"--status") != std::wstring::npos);
    bool isReveal  = (args.find(L"--reveal") != std::wstring::npos);

    UINT cmdMsg = RegisterWindowMessageW(kSweetsightCmdMsgName);
    UINT legacyCmdMsg = RegisterWindowMessageW(kLegacyTaskbarCmdMsgName);
    HWND trayHwnd = FindWindowW(L"Shell_TrayWnd", nullptr);

    bool isDefaultAttach = (!isStatus && !isRestore && !isDump && !isReveal && !isRefresh);
    HANDLE hSingleMutex = nullptr;
    if (isDefaultAttach) {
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
        return cleanupAndExit(1);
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
