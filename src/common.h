#pragma once

#include <windows.h>
#include <guiddef.h>
#include <atomic>

// Global DLL state (defined in dll_main.cpp)
extern HMODULE g_module;
extern std::atomic<LONG> g_refCount;
extern UINT g_cmdMsg;

// Version & Registry configuration
static constexpr LPCWSTR kSweetsightVersion = L"2.0";
static constexpr LPCWSTR kSweetsightRegKey  = L"Software\\Sweetsight";

// Unique COM CLSIDs for Sweetsight XAML Diagnostics TAPs inside explorer.exe
// Taskbar (Windows.UI.Xaml.dll): {7A4C8F52-9B4E-4D8F-AC23-5F8E6D9B4A2A}
static constexpr CLSID CLSID_SweetsightTaskbarTap = {
    0x7a4c8f52, 0x9b4e, 0x4d8f, {0xac, 0x23, 0x5f, 0x8e, 0x6d, 0x9b, 0x4a, 0x2a}
};

// File Explorer WinUI 3 (Microsoft.Internal.FrameworkUdk.dll): {8B5D9063-AC5F-4E90-BD34-609F7E0C5B3B}
static constexpr CLSID CLSID_SweetsightExplorerTap = {
    0x8b5d9063, 0xac5f, 0x4e90, {0xbd, 0x34, 0x60, 0x9f, 0x7e, 0x0c, 0x5b, 0x3b}
};

// Registered window message for UI-thread IPC when Shell_TrayWnd is directly reachable
static constexpr LPCWSTR kSweetsightCmdMsgName = L"Sweetsight_ControlMsg_v1";
static constexpr LPCWSTR kLegacyTaskbarCmdMsgName = L"TransparentTaskbar_ControlMsg_v1";

// Cross-desktop named Win32 events (same session, works from any desktop/terminal)
static constexpr LPCWSTR kEvtAlive    = L"Local\\Sweetsight_Alive_v1";
static constexpr LPCWSTR kEvtApply    = L"Local\\Sweetsight_Evt_Apply";
static constexpr LPCWSTR kEvtRestore  = L"Local\\Sweetsight_Evt_Restore";
static constexpr LPCWSTR kEvtRefresh  = L"Local\\Sweetsight_Evt_Refresh";
static constexpr LPCWSTR kEvtDump     = L"Local\\Sweetsight_Evt_Dump";
static constexpr LPCWSTR kEvtReveal   = L"Local\\Sweetsight_Evt_Reveal";
static constexpr LPCWSTR kLoaderMutex = L"Local\\Sweetsight_Loader_Mutex";

// Legacy event name for upgrade detection from TransparentTaskbar
static constexpr LPCWSTR kLegacyEvtAliveV3 = L"Local\\TransparentTaskbar_Alive_v3";

enum SweetsightCmd : WPARAM {
    SS_CMD_PING    = 1,
    SS_CMD_APPLY   = 2,
    SS_CMD_RESTORE = 3,
    SS_CMD_REFRESH = 4,
    SS_CMD_DUMP    = 5,
    SS_CMD_REVEAL  = 6,
};

static constexpr LRESULT SS_PING_MAGIC      = 0x53533101; // "SS1\x01"
static constexpr LRESULT TB_PING_MAGIC_V1   = 0x54424F4B; // "TBOK"
static constexpr LRESULT TB_PING_MAGIC_V3   = 0x54423303; // "TB3\x03"
