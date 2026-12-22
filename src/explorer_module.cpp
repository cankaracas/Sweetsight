// explorer_module.cpp — Liquid Glass (Desktop Acrylic) File Explorer engine for Sweetsight
// Event-driven CabinetWClass tracker + DWM Acrylic + CFG-safe IAT GDI/UxTheme glass + alpha-safe text.

#include "explorer_module.h"
#include "explorer_xaml_tap.h"
#include "iat_hook.h"
#include "common.h"
#include "diag_log.h"

#include <dwmapi.h>
#include <uxtheme.h>
#include <vssym32.h>
#include <tlhelp32.h>
#include <shlobj.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_SYSTEMBACKDROP_TYPE
#define DWMWA_SYSTEMBACKDROP_TYPE 38
#endif
#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif
#ifndef DWMSBT_AUTO
#define DWMSBT_AUTO 0
#endif
#ifndef DWMSBT_NONE
#define DWMSBT_NONE 1
#endif
#ifndef DWMSBT_TRANSIENTWINDOW
#define DWMSBT_TRANSIENTWINDOW 3
#endif
#ifndef DWMSBT_TABBEDWINDOW
#define DWMSBT_TABBEDWINDOW 4
#endif

struct SweetsightAccentPolicy {
    int AccentState;
    int AccentFlags;
    int GradientColor;
    int AnimationId;
};

struct SweetsightWinCompAttrData {
    DWORD Attrib;
    PVOID pvData;
    SIZE_T cbData;
};

using FnSetWindowCompositionAttribute = BOOL(WINAPI*)(HWND, SweetsightWinCompAttrData*);
FnSetWindowCompositionAttribute g_pSetWindowCompositionAttribute = nullptr;

namespace {

constexpr size_t kMaxGlassCabinets = 64;
constexpr UINT kWmApplyCabinet = WM_APP + 0x410;
constexpr UINT kWmRefreshAll   = WM_APP + 0x411;
constexpr UINT kWmRestoreAll   = WM_APP + 0x412;

std::atomic<bool> g_explorerActive{false};
std::atomic<bool> g_isLightTheme{false};
std::atomic<bool> g_hooksInstalled{false};
std::atomic<bool> g_explorerFaulted{false};
std::atomic<DWORD> g_explorerWorkerTid{0};

enum class Ordinal74Status : int {
    Untested = 0,
    Passed   = 1,
    Failed   = 2,
};
std::atomic<int> g_ordinal74Status{static_cast<int>(Ordinal74Status::Untested)};
std::atomic<bool> g_usingSwcaFallback{false};

SRWLOCK g_cabinetLock = SRWLOCK_INIT;
HWND g_glassCabinets[kMaxGlassCabinets]{};
std::atomic<size_t> g_glassCabinetCount{0};
std::unordered_set<HWND> g_everStyledCabinets;

HBRUSH g_alphaBrush = nullptr;

// Original function pointers (captured before IAT patching)
decltype(&DwmExtendFrameIntoClientArea) g_origDwmExtendFrame = nullptr;
decltype(&DwmSetWindowAttribute)        g_origDwmSetWindowAttr = nullptr;
decltype(&BeginPaint)                   g_origBeginPaint = nullptr;
decltype(&EndPaint)                     g_origEndPaint = nullptr;
decltype(&CreateCompatibleDC)           g_origCreateCompatibleDC = nullptr;
decltype(&DeleteDC)                     g_origDeleteDC = nullptr;
decltype(&FillRect)                     g_origFillRect = nullptr;
decltype(&PatBlt)                       g_origPatBlt = nullptr;
decltype(&ExtTextOutW)                  g_origExtTextOutW = nullptr;
decltype(&DrawTextW)                    g_origDrawTextW = nullptr;
decltype(&DrawThemeBackground)          g_origDrawThemeBackground = nullptr;
decltype(&DrawThemeBackgroundEx)        g_origDrawThemeBackgroundEx = nullptr;
decltype(&DrawThemeTextEx)              g_origDrawThemeTextEx = nullptr;

using FnGetThemeClass = HRESULT(WINAPI*)(HTHEME hTheme, LPWSTR pszClassName, int cchClassName);
FnGetThemeClass g_pGetThemeClass = nullptr;

LONG CaptureSehException(EXCEPTION_POINTERS* ep, DWORD* outCode, void** outAddr) {
    if (ep && ep->ExceptionRecord) {
        *outCode = ep->ExceptionRecord->ExceptionCode;
        *outAddr = ep->ExceptionRecord->ExceptionAddress;
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

bool VerifyOrdinal74Safe(FnGetThemeClass fn, HTHEME hTheme, wchar_t* outBuf, int cch) {
    if (!fn || !hTheme || !outBuf || cch <= 0) return false;
    HRESULT hr = E_FAIL;
    DWORD excCode = 0;
    void* excAddr = nullptr;
    __try {
        hr = fn(hTheme, outBuf, cch);
    } __except (CaptureSehException(GetExceptionInformation(), &excCode, &excAddr)) {
        LogSehException(L"ExplorerModule", L"GetThemeClass_SelfTest", excCode, excAddr);
        return false;
    }
    return SUCCEEDED(hr);
}

void HandleExplorerHookFault(const wchar_t* hookName, DWORD excCode, void* excAddr) {
    if (!g_explorerFaulted.exchange(true, std::memory_order_acq_rel)) {
        g_explorerActive.store(false, std::memory_order_release);
        LogSehException(L"ExplorerModule", hookName, excCode, excAddr);
        CircuitBreaker_SetExplorerDisabled(hookName);
        UninstallAllIatHooks();
        g_hooksInstalled.store(false, std::memory_order_release);
        if (DWORD tid = g_explorerWorkerTid.load(std::memory_order_acquire)) {
            PostThreadMessageW(tid, kWmRestoreAll, 0, 0);
        }
    }
}

// Dark mode theme fill colors
constexpr size_t kMaxThemeColors = 16;
SRWLOCK g_themeColorLock = SRWLOCK_INIT;
COLORREF g_darkBgColors[kMaxThemeColors]{};
size_t g_darkBgColorCount = 0;

// Gamma-boosted alpha LUTs for ClearType text on glass
BYTE g_darkTextAlphaLut[256]{};
BYTE g_lightTextAlphaLut[256]{};
bool g_lutsInitialized = false;

void InitAlphaLuts() {
    if (g_lutsInitialized) return;
    g_lutsInitialized = true;
    for (int i = 0; i < 256; ++i) {
        double norm = i / 255.0;
        // Slight gamma lift keeps ClearType stems crisp on translucent Acrylic
        double d = std::pow(norm, 0.72) * 255.0;
        double l = std::pow(norm, 0.65) * 255.0;
        g_darkTextAlphaLut[i]  = static_cast<BYTE>(std::clamp<int>(static_cast<int>(std::lround(d)), 0, 255));
        g_lightTextAlphaLut[i] = static_cast<BYTE>(std::clamp<int>(static_cast<int>(std::lround(l)), 0, 255));
    }
}

void CreateAlphaBrush() {
    if (g_alphaBrush) return;
    struct {
        BITMAPINFOHEADER header;
        DWORD bits[1];
    } dib = {{sizeof(BITMAPINFOHEADER), 1, 1, 1, 32, BI_RGB}, {0xFF000000}};
    g_alphaBrush = CreateDIBPatternBrushPt(&dib, DIB_RGB_COLORS);
}

void DeleteAlphaBrush() {
    if (g_alphaBrush) {
        DeleteObject(g_alphaBrush);
        g_alphaBrush = nullptr;
    }
}

bool ReadAppsUseLightTheme() {
    DWORD val = 0;
    DWORD cb = sizeof(val);
    if (RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"AppsUseLightTheme",
            RRF_RT_REG_DWORD,
            nullptr,
            &val,
            &cb) == ERROR_SUCCESS) {
        return val != 0;
    }
    return false;
}

void RefreshDarkModeBackgroundColors() {
    static constexpr struct {
        PCWSTR themeClass;
        int partId;
    } kParts[] = {
        {L"DarkMode::ItemsView", 0},
        {L"DarkMode::ExplorerNavPane", 0},
        {L"DarkMode::ExplorerStatusBar", 0},
        {L"DarkMode::ReadingPane", 1},
        {L"DarkMode::ProperTree", 2},
        {L"DarkMode::ControlHost", 0},
        {L"DarkMode::Header", 0},
    };

    COLORREF colors[kMaxThemeColors]{};
    size_t count = 0;

    for (const auto& p : kParts) {
        HTHEME hTheme = OpenThemeData(nullptr, p.themeClass);
        if (hTheme) {
            COLORREF c = 0;
            if (SUCCEEDED(GetThemeColor(hTheme, p.partId, 0, TMT_FILLCOLOR, &c))) {
                bool dup = false;
                for (size_t i = 0; i < count; ++i) {
                    if (colors[i] == c) { dup = true; break; }
                }
                if (!dup && count < kMaxThemeColors) {
                    colors[count++] = c;
                }
            }
            CloseThemeData(hTheme);
        }
    }

    // Standard Win11 Dark Mode Explorer background fallbacks
    static constexpr COLORREF kFallbacks[] = {
        RGB(0x19, 0x19, 0x19),
        RGB(0x1A, 0x1A, 0x1A),
        RGB(0x1C, 0x1C, 0x1C),
        RGB(0x1E, 0x1E, 0x1E),
        RGB(0x1F, 0x1F, 0x1F),
        RGB(0x20, 0x20, 0x20),
        RGB(0x21, 0x21, 0x21),
    };
    for (COLORREF fb : kFallbacks) {
        bool dup = false;
        for (size_t i = 0; i < count; ++i) {
            if (colors[i] == fb) { dup = true; break; }
        }
        if (!dup && count < kMaxThemeColors) {
            colors[count++] = fb;
        }
    }

    AcquireSRWLockExclusive(&g_themeColorLock);
    for (size_t i = 0; i < count; ++i) g_darkBgColors[i] = colors[i];
    g_darkBgColorCount = count;
    ReleaseSRWLockExclusive(&g_themeColorLock);
}

bool IsCabinetWClassWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    wchar_t cls[32]{};
    if (GetClassNameW(hwnd, cls, 32) == 0) return false;
    return _wcsicmp(cls, L"CabinetWClass") == 0;
}

bool IsGlassCabinet(HWND hwnd) {
    if (!hwnd || g_glassCabinetCount.load(std::memory_order_relaxed) == 0) return false;
    AcquireSRWLockShared(&g_cabinetLock);
    size_t n = g_glassCabinetCount.load(std::memory_order_relaxed);
    bool found = false;
    for (size_t i = 0; i < n; ++i) {
        if (g_glassCabinets[i] == hwnd) {
            found = true;
            break;
        }
    }
    ReleaseSRWLockShared(&g_cabinetLock);
    return found;
}

bool IsGlassCabinetPart(HWND hwnd) {
    if (!hwnd || g_glassCabinetCount.load(std::memory_order_relaxed) == 0) return false;
    HWND root = GetAncestor(hwnd, GA_ROOT);
    return root ? IsGlassCabinet(root) : false;
}

struct GlassThreadEntry {
    DWORD tid;
    HWND hwnd;
};
GlassThreadEntry g_glassThreads[kMaxGlassCabinets]{};
std::atomic<size_t> g_glassThreadCount{0};

void RebuildGlassThreadsLocked() {
    size_t n = g_glassCabinetCount.load(std::memory_order_relaxed);
    size_t tc = 0;
    for (size_t i = 0; i < n && tc < kMaxGlassCabinets; ++i) {
        HWND h = g_glassCabinets[i];
        DWORD tid = h ? GetWindowThreadProcessId(h, nullptr) : 0;
        if (!tid) continue;
        bool dup = false;
        for (size_t j = 0; j < tc; ++j) {
            if (g_glassThreads[j].tid == tid) { dup = true; break; }
        }
        if (!dup) {
            g_glassThreads[tc++] = GlassThreadEntry{tid, h};
        }
    }
    g_glassThreadCount.store(tc, std::memory_order_release);
}

HWND GetGlassCabinetForCurrentThread() {
    size_t tc = g_glassThreadCount.load(std::memory_order_acquire);
    if (tc == 0) return nullptr;
    DWORD curTid = GetCurrentThreadId();
    AcquireSRWLockShared(&g_cabinetLock);
    size_t n = g_glassThreadCount.load(std::memory_order_relaxed);
    HWND found = nullptr;
    for (size_t i = 0; i < n; ++i) {
        if (g_glassThreads[i].tid == curTid) {
            found = g_glassThreads[i].hwnd;
            break;
        }
    }
    ReleaseSRWLockShared(&g_cabinetLock);
    return found;
}

void RegisterGlassCabinet(HWND hwnd) {
    if (!hwnd) return;
    AcquireSRWLockExclusive(&g_cabinetLock);
    size_t n = g_glassCabinetCount.load(std::memory_order_relaxed);
    bool exists = false;
    for (size_t i = 0; i < n; ++i) {
        if (g_glassCabinets[i] == hwnd) { exists = true; break; }
    }
    if (!exists && n < kMaxGlassCabinets) {
        g_glassCabinets[n] = hwnd;
        g_glassCabinetCount.store(n + 1, std::memory_order_release);
    }
    g_everStyledCabinets.insert(hwnd);
    RebuildGlassThreadsLocked();
    ReleaseSRWLockExclusive(&g_cabinetLock);
}

void UnregisterGlassCabinet(HWND hwnd) {
    if (!hwnd) return;
    AcquireSRWLockExclusive(&g_cabinetLock);
    size_t n = g_glassCabinetCount.load(std::memory_order_relaxed);
    for (size_t i = 0; i < n; ++i) {
        if (g_glassCabinets[i] == hwnd) {
            g_glassCabinets[i] = g_glassCabinets[n - 1];
            g_glassCabinets[n - 1] = nullptr;
            g_glassCabinetCount.store(n - 1, std::memory_order_release);
            break;
        }
    }
    RebuildGlassThreadsLocked();
    ReleaseSRWLockExclusive(&g_cabinetLock);
}

// Per-thread DC tracking for BeginPaint/EndPaint & comctl32 double-buffering
struct DCWnd {
    HWND hwnd;
    bool isGlass;
};

struct DoubleBufferDC {
    HDC hdc;
    DCWnd wnd;
};

thread_local DCWnd g_paintingWnds[8]{};
thread_local size_t g_paintingWndCount = 0;

thread_local DoubleBufferDC g_doubleBufferDCs[8]{};
thread_local size_t g_doubleBufferDCCount = 0;

thread_local bool g_inAlphaText = false;

void PopPaintingWnd(HWND hwnd) {
    for (size_t i = g_paintingWndCount; i > 0; --i) {
        if (g_paintingWnds[i - 1].hwnd == hwnd) {
            g_paintingWndCount = i - 1;
            return;
        }
    }
}

const DCWnd* GetMemoryDCWnd(HDC hdc) {
    for (size_t i = 0; i < g_doubleBufferDCCount; ++i) {
        if (g_doubleBufferDCs[i].hdc == hdc) {
            return &g_doubleBufferDCs[i].wnd;
        }
    }
    return g_paintingWndCount ? &g_paintingWnds[g_paintingWndCount - 1] : nullptr;
}

HWND GetGlassDCWnd(HDC hdc) {
    if (!g_explorerActive.load(std::memory_order_relaxed) ||
        g_glassCabinetCount.load(std::memory_order_relaxed) == 0 ||
        !hdc) {
        return nullptr;
    }

    HWND hwnd = WindowFromDC(hdc);
    if (hwnd) {
        return IsGlassCabinetPart(hwnd) ? hwnd : nullptr;
    }

    const DCWnd* memWnd = GetMemoryDCWnd(hdc);
    if (memWnd && memWnd->isGlass) {
        return memWnd->hwnd;
    }

    // DUser.dll / UxTheme.dll BufferedPaint memory DCs created on a glass CabinetWClass UI thread
    return GetGlassCabinetForCurrentThread();
}

bool IsOpaqueEditControl(HWND hwnd) {
    if (!hwnd) return false;
    wchar_t cls[16]{};
    return GetClassNameW(hwnd, cls, 16) > 0 && _wcsicmp(cls, L"Edit") == 0;
}

bool IsSysTreeViewWindow(HWND hwnd) {
    if (!hwnd) return false;
    wchar_t cls[24]{};
    return GetClassNameW(hwnd, cls, 24) > 0 && _wcsicmp(cls, L"SysTreeView32") == 0;
}

bool IsTreeViewNeutralBgBrush(HDC hdc, HBRUSH hbr) {
    COLORREF color = 0;
    if (hbr == reinterpret_cast<HBRUSH>(static_cast<ULONG_PTR>(COLOR_WINDOW + 1))) {
        return true;
    }
    if (hbr == GetStockObject(DC_BRUSH)) {
        color = GetDCBrushColor(hdc);
    } else {
        LOGBRUSH lb{};
        if (GetObjectW(hbr, sizeof(lb), &lb) != sizeof(lb) || lb.lbStyle != BS_SOLID) {
            return false;
        }
        color = lb.lbColor;
    }
    BYTE r = GetRValue(color);
    BYTE g = GetGValue(color);
    BYTE b = GetBValue(color);
    int diff = std::max({std::abs(r - g), std::abs(g - b), std::abs(r - b)});
    if (diff > 10) return false;
    if (!g_isLightTheme.load(std::memory_order_relaxed)) {
        return r <= 0x38;
    }
    return r >= 0xE6;
}

void SetTreeViewsBkColor(HWND cabinetHwnd, bool restore, bool isLight) {
    struct Ctx {
        bool restore;
        bool isLight;
    } ctx{restore, isLight};

    EnumChildWindows(cabinetHwnd, [](HWND child, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        if (IsSysTreeViewWindow(child)) {
            LPARAM bk = (c->restore || c->isLight) ? static_cast<LPARAM>(0xFFFFFFFF) /*CLR_DEFAULT*/ : static_cast<LPARAM>(RGB(0, 0, 0));
            SendMessageTimeoutW(child, 0x111D /*TVM_SETBKCOLOR*/, 0, bk, SMTO_ABORTIFHUNG | SMTO_NORMAL, 100, nullptr);
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
}

bool IsWindowBackgroundColor(COLORREF color) {
    if (color == GetSysColor(COLOR_WINDOW)) return true;
    if (!g_isLightTheme.load(std::memory_order_relaxed)) {
        AcquireSRWLockShared(&g_themeColorLock);
        for (size_t i = 0; i < g_darkBgColorCount; ++i) {
            if (g_darkBgColors[i] == color) {
                ReleaseSRWLockShared(&g_themeColorLock);
                return true;
            }
        }
        ReleaseSRWLockShared(&g_themeColorLock);
    }
    return false;
}

bool IsWindowBackgroundBrush(HDC hdc, HBRUSH hbr) {
    if (hbr == reinterpret_cast<HBRUSH>(static_cast<ULONG_PTR>(COLOR_WINDOW + 1))) {
        return true;
    }
    COLORREF color = 0;
    if (hbr == GetStockObject(DC_BRUSH)) {
        color = GetDCBrushColor(hdc);
    } else {
        LOGBRUSH lb{};
        if (GetObjectW(hbr, sizeof(lb), &lb) != sizeof(lb) || lb.lbStyle != BS_SOLID) {
            return false;
        }
        color = lb.lbColor;
    }
    return IsWindowBackgroundColor(color);
}

void MakeOpaqueAlpha(HDC hdc, int x, int y, int w, int h) {
    if (!g_alphaBrush || !g_origPatBlt || w <= 0 || h <= 0) return;
    HGDIOBJ prev = SelectObject(hdc, g_alphaBrush);
    if (!prev) return;
    constexpr DWORD kRopDestOrPattern = 0x00FA0089;
    g_origPatBlt(hdc, x, y, w, h, kRopDestOrPattern);
    SelectObject(hdc, prev);
}

bool CalcExtTextOutRect(
    HDC hdc, int x, int y, UINT options, const RECT* lprect,
    LPCWSTR lpString, UINT c, const INT* lpDx, RECT* outRect) {

    SIZE textSize{};
    if (!GetTextExtentPoint32W(hdc, lpString, static_cast<int>(c), &textSize)) {
        return false;
    }

    if (lpDx) {
        int dx = 0;
        int dy = 0;
        UINT stride = (options & ETO_PDY) ? 2 : 1;
        for (UINT i = 0; i < c; ++i) {
            dx += lpDx[i * stride];
            if (options & ETO_PDY) dy += lpDx[i * stride + 1];
        }
        textSize.cx = std::max<LONG>(textSize.cx, dx);
        textSize.cy += std::abs(dy);
    }

    UINT align = GetTextAlign(hdc);
    switch (align & (TA_BOTTOM | TA_BASELINE)) {
        case TA_BASELINE: {
            TEXTMETRICW tm{};
            if (GetTextMetricsW(hdc, &tm)) y -= tm.tmAscent;
            break;
        }
        case TA_BOTTOM:
            y -= textSize.cy;
            break;
    }

    switch (align & (TA_RIGHT | TA_CENTER)) {
        case TA_CENTER:
            x -= textSize.cx / 2;
            break;
        case TA_RIGHT:
            x -= textSize.cx;
            break;
    }

    SetRect(outRect, x, y, x + textSize.cx, y + textSize.cy);
    if (lprect) {
        if (options & ETO_CLIPPED) IntersectRect(outRect, outRect, lprect);
        if (options & ETO_OPAQUE) UnionRect(outRect, outRect, lprect);
    }
    return !IsRectEmpty(outRect);
}

// ---------------- IAT Hook Handlers ----------------

void SetAccentBlurBehind(HWND hWnd, bool enable, bool isLight) {
    HRGN hRgn = enable ? CreateRectRgn(0, 0, -1, -1) : nullptr;
    DWM_BLURBEHIND bb{};
    bb.dwFlags = DWM_BB_ENABLE | (enable ? (DWM_BB_BLURREGION | DWM_BB_TRANSITIONONMAXIMIZED) : 0u);
    bb.fEnable = enable ? TRUE : FALSE;
    bb.hRgnBlur = hRgn;
    bb.fTransitionOnMaximized = enable ? TRUE : FALSE;
    DwmEnableBlurBehindWindow(hWnd, &bb);
    if (hRgn) DeleteObject(hRgn);

    if (!enable) {
        if (g_origDwmSetWindowAttr) {
            BOOL useHostBackdrop = TRUE;
            g_origDwmSetWindowAttr(hWnd, DWMWA_USE_HOSTBACKDROPBRUSH, &useHostBackdrop, sizeof(useHostBackdrop));
        }
        return;
    }

    if (!g_pSetWindowCompositionAttribute) {
        g_pSetWindowCompositionAttribute = reinterpret_cast<FnSetWindowCompositionAttribute>(
            GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute"));
    }

    bool swcaOk = false;
    if (g_pSetWindowCompositionAttribute) {
        // AABBGGRR: Seamless Translucent Windows crisp glass balance (~15% dark / ~22% light)
        // Dark:  alpha=0x26 (~15%), RGB(24, 24, 26) -> vibrant royal blue/behind-window reflection (matches reference)
        // Light: alpha=0x38 (~22%), RGB(242, 246, 250) -> clean crisp frosted glass
        SweetsightAccentPolicy policy{};
        policy.AccentState = 4; // ACCENT_ENABLE_ACRYLICBLURBEHIND
        policy.AccentFlags = 0;
        policy.GradientColor = isLight ? static_cast<int>(0x38FAF6F2) : static_cast<int>(0x261A1818);
        policy.AnimationId = 0;

        SweetsightWinCompAttrData data{19 /*WCA_ACCENT_POLICY*/, &policy, sizeof(policy)};
        swcaOk = (g_pSetWindowCompositionAttribute(hWnd, &data) != FALSE);
    }

    if (!swcaOk && g_origDwmSetWindowAttr) {
        int transient = DWMSBT_TRANSIENTWINDOW;
        g_origDwmSetWindowAttr(hWnd, DWMWA_SYSTEMBACKDROP_TYPE, &transient, sizeof(transient));
        if (!g_usingSwcaFallback.exchange(true, std::memory_order_acq_rel)) {
            LogDiagEvent(L"WARN", L"ExplorerModule", L"SetWindowCompositionAttribute unavailable; falling back to DWMSBT_TRANSIENTWINDOW");
        }
    }

    if (g_origDwmSetWindowAttr) {
        int cornerPref = 2; // DWMWCP_ROUND
        g_origDwmSetWindowAttr(hWnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &cornerPref, sizeof(cornerPref));
        COLORREF borderColor = isLight ? 0x00D8D0CC : 0x004C4646; // Subtle crisp glass edge
        g_origDwmSetWindowAttr(hWnd, 34 /*DWMWA_BORDER_COLOR*/, &borderColor, sizeof(borderColor));
    }
}

HRESULT WINAPI Impl_DwmExtendFrameIntoClientArea(HWND hWnd, const MARGINS* pMarInset) {
    if (g_explorerActive.load(std::memory_order_relaxed) && IsGlassCabinet(hWnd)) {
        MARGINS fullGlass = {-1, -1, -1, -1};
        return g_origDwmExtendFrame(hWnd, &fullGlass);
    }
    return g_origDwmExtendFrame(hWnd, pMarInset);
}

HRESULT WINAPI Impl_DwmSetWindowAttribute(HWND hwnd, DWORD dwAttribute, LPCVOID pvAttribute, DWORD cbAttribute) {
    if (g_explorerActive.load(std::memory_order_relaxed) && IsGlassCabinet(hwnd)) {
        if (dwAttribute == DWMWA_SYSTEMBACKDROP_TYPE) {
            int noneBackdrop = DWMSBT_NONE;
            HRESULT hr = g_origDwmSetWindowAttr(hwnd, dwAttribute, &noneBackdrop, sizeof(noneBackdrop));
            SetAccentBlurBehind(hwnd, true, g_isLightTheme.load(std::memory_order_relaxed));
            return hr;
        }
        if (dwAttribute == DWMWA_USE_HOSTBACKDROPBRUSH) {
            SetAccentBlurBehind(hwnd, true, g_isLightTheme.load(std::memory_order_relaxed));
            return S_OK;
        }
    }
    return g_origDwmSetWindowAttr(hwnd, dwAttribute, pvAttribute, cbAttribute);
}

HDC WINAPI Impl_BeginPaint(HWND hWnd, LPPAINTSTRUCT lpPaint) {
    bool pushed = false;
    if (g_explorerActive.load(std::memory_order_relaxed) &&
        g_glassCabinetCount.load(std::memory_order_relaxed) > 0 &&
        g_paintingWndCount < ARRAYSIZE(g_paintingWnds)) {
        g_paintingWnds[g_paintingWndCount++] = DCWnd{hWnd, IsGlassCabinetPart(hWnd)};
        pushed = true;
    }
    HDC hdc = g_origBeginPaint(hWnd, lpPaint);
    if (!hdc && pushed) {
        PopPaintingWnd(hWnd);
    }
    return hdc;
}

BOOL WINAPI Impl_EndPaint(HWND hWnd, const PAINTSTRUCT* lpPaint) {
    PopPaintingWnd(hWnd);
    return g_origEndPaint(hWnd, lpPaint);
}

HDC WINAPI Impl_CreateCompatibleDC(HDC hdc) {
    if (g_inAlphaText) return g_origCreateCompatibleDC(hdc);
    HDC memDC = g_origCreateCompatibleDC(hdc);
    if (memDC &&
        g_explorerActive.load(std::memory_order_relaxed) &&
        g_glassCabinetCount.load(std::memory_order_relaxed) > 0 &&
        g_doubleBufferDCCount < ARRAYSIZE(g_doubleBufferDCs)) {
        HWND hwnd = hdc ? WindowFromDC(hdc) : nullptr;
        if (hwnd) {
            g_doubleBufferDCs[g_doubleBufferDCCount++] = DoubleBufferDC{memDC, DCWnd{hwnd, IsGlassCabinetPart(hwnd)}};
        } else if (g_paintingWndCount > 0) {
            g_doubleBufferDCs[g_doubleBufferDCCount++] = DoubleBufferDC{memDC, g_paintingWnds[g_paintingWndCount - 1]};
        }
    }
    return memDC;
}

BOOL WINAPI Impl_DeleteDC(HDC hdc) {
    for (size_t i = 0; i < g_doubleBufferDCCount; ++i) {
        if (g_doubleBufferDCs[i].hdc == hdc) {
            g_doubleBufferDCs[i] = g_doubleBufferDCs[--g_doubleBufferDCCount];
            break;
        }
    }
    return g_origDeleteDC(hdc);
}

int WINAPI Impl_FillRect(HDC hDC, const RECT* lprc, HBRUSH hbr) {
    if (g_inAlphaText) return g_origFillRect(hDC, lprc, hbr);
    HWND hwnd = GetGlassDCWnd(hDC);
    if (!hwnd || !lprc) {
        return g_origFillRect(hDC, lprc, hbr);
    }

    if (IsOpaqueEditControl(hwnd)) {
        int res = g_origFillRect(hDC, lprc, hbr);
        if (res) MakeOpaqueAlpha(hDC, lprc->left, lprc->top, lprc->right - lprc->left, lprc->bottom - lprc->top);
        return res;
    }

    if (IsWindowBackgroundBrush(hDC, hbr) ||
        (IsSysTreeViewWindow(hwnd) && IsTreeViewNeutralBgBrush(hDC, hbr))) {
        hbr = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    }
    return g_origFillRect(hDC, lprc, hbr);
}

BOOL WINAPI Impl_PatBlt(HDC hdc, int x, int y, int w, int h, DWORD rop) {
    if (g_inAlphaText) return g_origPatBlt(hdc, x, y, w, h, rop);
    HWND hwnd = (rop == PATCOPY) ? GetGlassDCWnd(hdc) : nullptr;
    if (!hwnd) {
        return g_origPatBlt(hdc, x, y, w, h, rop);
    }

    if (IsOpaqueEditControl(hwnd)) {
        BOOL res = g_origPatBlt(hdc, x, y, w, h, rop);
        if (res) MakeOpaqueAlpha(hdc, x, y, w, h);
        return res;
    }

    HBRUSH curBrush = static_cast<HBRUSH>(GetCurrentObject(hdc, OBJ_BRUSH));
    if (IsWindowBackgroundBrush(hdc, curBrush) ||
        (IsSysTreeViewWindow(hwnd) && IsTreeViewNeutralBgBrush(hdc, curBrush))) {
        HGDIOBJ prev = SelectObject(hdc, GetStockObject(BLACK_BRUSH));
        BOOL res = g_origPatBlt(hdc, x, y, w, h, rop);
        SelectObject(hdc, prev);
        return res;
    }
    return g_origPatBlt(hdc, x, y, w, h, rop);
}

BOOL WINAPI Impl_ExtTextOutW(
    HDC hdc, int x, int y, UINT options, const RECT* lprect,
    LPCWSTR lpString, UINT c, const INT* lpDx) {

    if (g_inAlphaText || !lpString || c == 0 || (options & ETO_GLYPH_INDEX) ||
        (GetTextAlign(hdc) & TA_UPDATECP) || !GetGlassDCWnd(hdc)) {
        return g_origExtTextOutW(hdc, x, y, options, lprect, lpString, c, lpDx);
    }

    if ((options & (ETO_OPAQUE | ETO_CLIPPED)) && (!lprect || IsRectEmpty(lprect))) {
        return g_origExtTextOutW(hdc, x, y, options, lprect, lpString, c, lpDx);
    }

    RECT textRect{};
    if (!CalcExtTextOutRect(hdc, x, y, options, lprect, lpString, c, lpDx, &textRect)) {
        return g_origExtTextOutW(hdc, x, y, options, lprect, lpString, c, lpDx);
    }

    struct AlphaGuard {
        bool& f;
        ~AlphaGuard() { f = false; }
    };
    g_inAlphaText = true;
    AlphaGuard guard{g_inAlphaText};

    if (options & ETO_OPAQUE) {
        COLORREF bk = GetBkColor(hdc);
        if (bk == GetSysColor(COLOR_HIGHLIGHT)) {
            BP_PAINTPARAMS pp = {sizeof(pp)};
            HDC memBk = nullptr;
            HPAINTBUFFER hpbBk = BeginBufferedPaint(hdc, lprect, BPBF_TOPDOWNDIB, &pp, &memBk);
            if (hpbBk) {
                g_origFillRect(memBk, lprect, GetSysColorBrush(COLOR_HIGHLIGHT));
                BufferedPaintSetAlpha(hpbBk, lprect, 255);
                EndBufferedPaint(hpbBk, TRUE);
            }
        } else {
            HBRUSH br = CreateSolidBrush(bk);
            Impl_FillRect(hdc, lprect, br);
            DeleteObject(br);
        }
    }

    BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    BP_PAINTPARAMS params = {sizeof(params)};
    params.dwFlags = BPPF_ERASE | BPPF_NOCLIP;
    params.pBlendFunction = &blend;

    HDC memDC = nullptr;
    HPAINTBUFFER hpb = BeginBufferedPaint(hdc, &textRect, BPBF_TOPDOWNDIB, &params, &memDC);
    if (!hpb) {
        return g_origExtTextOutW(hdc, x, y, options, lprect, lpString, c, lpDx);
    }

    HGDIOBJ prevFont = SelectObject(memDC, GetCurrentObject(hdc, OBJ_FONT));
    SetTextAlign(memDC, GetTextAlign(hdc));
    SetLayout(memDC, GetLayout(hdc));
    SetBkMode(memDC, TRANSPARENT);
    SetTextColor(memDC, RGB(255, 255, 255));

    BOOL ok = g_origExtTextOutW(memDC, x, y, options & ~ETO_OPAQUE, lprect, lpString, c, lpDx);
    SelectObject(memDC, prevFont);

    RGBQUAD* pixels = nullptr;
    int rowWidth = 0;
    if (!ok || FAILED(GetBufferedPaintBits(hpb, &pixels, &rowWidth)) || !pixels) {
        EndBufferedPaint(hpb, FALSE);
        return g_origExtTextOutW(hdc, x, y, options, lprect, lpString, c, lpDx);
    }

    COLORREF tc = GetTextColor(hdc);
    BYTE tr = GetRValue(tc);
    BYTE tg = GetGValue(tc);
    BYTE tb = GetBValue(tc);
    bool darkText = (tr * 299 + tg * 587 + tb * 114) < 128000;
    const BYTE* lut = darkText ? g_darkTextAlphaLut : g_lightTextAlphaLut;

    int w = textRect.right - textRect.left;
    int h = textRect.bottom - textRect.top;
    for (int row = 0; row < h; ++row) {
        RGBQUAD* line = pixels + row * rowWidth;
        for (int col = 0; col < w; ++col) {
            RGBQUAD& px = line[col];
            BYTE cov = static_cast<BYTE>((px.rgbRed * 299 + px.rgbGreen * 587 + px.rgbBlue * 114) / 1000);
            BYTE a = lut[cov];
            px.rgbReserved = a;
            px.rgbRed      = static_cast<BYTE>(tr * a / 255);
            px.rgbGreen    = static_cast<BYTE>(tg * a / 255);
            px.rgbBlue     = static_cast<BYTE>(tb * a / 255);
        }
    }

    EndBufferedPaint(hpb, TRUE);
    return ok;
}

int WINAPI Impl_DrawTextW(HDC hdc, LPCWSTR lpchText, int cchText, LPRECT lprc, UINT format) {
    if (g_inAlphaText || !lpchText || !lprc || (format & DT_CALCRECT) || !GetGlassDCWnd(hdc)) {
        return g_origDrawTextW(hdc, lpchText, cchText, lprc, format);
    }

    // Route through DrawThemeTextEx / BufferedPaint with alpha preservation
    BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    BP_PAINTPARAMS params = {sizeof(params)};
    params.dwFlags = BPPF_ERASE | BPPF_NOCLIP;
    params.pBlendFunction = &blend;

    HDC memDC = nullptr;
    HPAINTBUFFER hpb = BeginBufferedPaint(hdc, lprc, BPBF_TOPDOWNDIB, &params, &memDC);
    if (!hpb) {
        return g_origDrawTextW(hdc, lpchText, cchText, lprc, format);
    }

    g_inAlphaText = true;
    HGDIOBJ prevFont = SelectObject(memDC, GetCurrentObject(hdc, OBJ_FONT));
    SetBkMode(memDC, TRANSPARENT);
    SetTextColor(memDC, RGB(255, 255, 255));
    int ret = g_origDrawTextW(memDC, lpchText, cchText, lprc, format);
    SelectObject(memDC, prevFont);
    g_inAlphaText = false;

    RGBQUAD* pixels = nullptr;
    int rowWidth = 0;
    if (ret <= 0 || FAILED(GetBufferedPaintBits(hpb, &pixels, &rowWidth)) || !pixels) {
        EndBufferedPaint(hpb, FALSE);
        return g_origDrawTextW(hdc, lpchText, cchText, lprc, format);
    }

    COLORREF tc = GetTextColor(hdc);
    BYTE tr = GetRValue(tc);
    BYTE tg = GetGValue(tc);
    BYTE tb = GetBValue(tc);
    bool darkText = (tr * 299 + tg * 587 + tb * 114) < 128000;
    const BYTE* lut = darkText ? g_darkTextAlphaLut : g_lightTextAlphaLut;

    int w = lprc->right - lprc->left;
    int h = lprc->bottom - lprc->top;
    for (int row = 0; row < h; ++row) {
        RGBQUAD* line = pixels + row * rowWidth;
        for (int col = 0; col < w; ++col) {
            RGBQUAD& px = line[col];
            BYTE cov = static_cast<BYTE>((px.rgbRed * 299 + px.rgbGreen * 587 + px.rgbBlue * 114) / 1000);
            BYTE a = lut[cov];
            px.rgbReserved = a;
            px.rgbRed      = static_cast<BYTE>(tr * a / 255);
            px.rgbGreen    = static_cast<BYTE>(tg * a / 255);
            px.rgbBlue     = static_cast<BYTE>(tb * a / 255);
        }
    }

    EndBufferedPaint(hpb, TRUE);
    return ret;
}

void FillRectWithAlpha(HDC hdc, LPCRECT pRect, COLORREF color, BYTE alpha) {
    if (!hdc || !pRect || IsRectEmpty(pRect) || !g_origFillRect) return;
    bool prevAlpha = g_inAlphaText;
    g_inAlphaText = true;

    BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    BP_PAINTPARAMS params = {sizeof(params)};
    params.dwFlags = BPPF_ERASE | BPPF_NOCLIP;
    params.pBlendFunction = &blend;

    HDC memDC = nullptr;
    HPAINTBUFFER hpb = BeginBufferedPaint(hdc, pRect, BPBF_TOPDOWNDIB, &params, &memDC);
    if (hpb && memDC) {
        COLORREF premul = RGB(
            GetRValue(color) * alpha / 255,
            GetGValue(color) * alpha / 255,
            GetBValue(color) * alpha / 255);
        HBRUSH br = CreateSolidBrush(premul);
        g_origFillRect(memDC, pRect, br);
        DeleteObject(br);
        BufferedPaintSetAlpha(hpb, pRect, alpha);
        EndBufferedPaint(hpb, TRUE);
    } else if (hpb) {
        EndBufferedPaint(hpb, FALSE);
    }

    g_inAlphaText = prevAlpha;
}

bool TryClearThemeBackground(HTHEME hTheme, HDC hdc, int iPartId, int iStateId, LPCRECT pRect, LPCRECT pClipRect) {
    HWND glassWnd = pRect ? GetGlassDCWnd(hdc) : nullptr;
    if (!g_pGetThemeClass || !glassWnd) return false;

    wchar_t themeClass[64]{};
    if (FAILED(g_pGetThemeClass(hTheme, themeClass, ARRAYSIZE(themeClass)))) return false;

    UINT dpi = GetDpiForWindow(glassWnd);
    if (!dpi) dpi = 96;
    auto scalePx = [dpi](int v) -> int { return std::max<int>(1, MulDiv(v, static_cast<int>(dpi), 96)); };

    bool light = g_isLightTheme.load(std::memory_order_relaxed);
    auto clearWithClip = [&](auto&& drawFn) {
        int saved = 0;
        if (pClipRect) {
            saved = SaveDC(hdc);
            IntersectClipRect(hdc, pClipRect->left, pClipRect->top, pClipRect->right, pClipRect->bottom);
        }
        g_origFillRect(hdc, pRect, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        drawFn();
        if (saved) RestoreDC(hdc, saved);
    };

    // 1. PreviewPane: transparent background + DPI-scaled whisper-thin glass hairline separator
    if (_wcsicmp(themeClass, L"PreviewPane") == 0) {
        if (iPartId == 1) {
            clearWithClip([]() {});
            return true;
        }
        if (iPartId == 3 || iPartId == 4) {
            clearWithClip([&]() {
                int w = pRect->right - pRect->left;
                int h = pRect->bottom - pRect->top;
                int lw = scalePx(1);
                RECT lineRc = *pRect;
                if (w <= h) {
                    int cx = pRect->left + w / 2;
                    lineRc = {cx, pRect->top, cx + lw, pRect->bottom};
                } else {
                    int cy = pRect->top + h / 2;
                    lineRc = {pRect->left, cy, pRect->right, cy + lw};
                }
                FillRectWithAlpha(hdc, &lineRc, light ? RGB(0, 0, 0) : RGB(255, 255, 255), 32);
            });
            return true;
        }
        return false;
    }

    // 2. Column Header (Header / ItemsView::Header): transparent glass + frosted hover/press
    if (wcsstr(themeClass, L"Header") != nullptr) {
        if (iPartId == 0) {
            clearWithClip([]() {});
            return true;
        }
        if (iPartId == 1 /*HP_HEADERITEM*/) {
            bool hot = (iStateId == 2 || iStateId == 5 || iStateId == 8 || iStateId == 11);
            bool pressed = (iStateId == 3 || iStateId == 6 || iStateId == 9 || iStateId == 12);
            clearWithClip([&]() {
                if (hot || pressed) {
                    FillRectWithAlpha(
                        hdc, pRect,
                        light ? RGB(0, 0, 0) : RGB(220, 225, 235),
                        hot ? 48 : 30);
                }
            });
            return true;
        }
        return false;
    }

    // 3. ScrollBar: transparent track/arrows + DPI-scaled sleek translucent thumb pill
    if (_wcsicmp(themeClass, L"ScrollBar") == 0) {
        if (iPartId == 1 /*ARROWBTN*/ || iPartId == 4 || iPartId == 5 || iPartId == 6 || iPartId == 7 || iPartId == 10) {
            clearWithClip([]() {});
            return true;
        }
        if (iPartId == 2 /*THUMBBTNHORZ*/ || iPartId == 3 /*THUMBBTNVERT*/) {
            clearWithClip([&]() {
                RECT tr = *pRect;
                int inset = scalePx(4);
                if (iPartId == 3 && (tr.right - tr.left) > inset * 2) {
                    tr.left += inset;
                    tr.right -= inset;
                } else if (iPartId == 2 && (tr.bottom - tr.top) > inset * 2) {
                    tr.top += inset;
                    tr.bottom -= inset;
                }
                bool hot = (iStateId == 2 || iStateId == 3);
                FillRectWithAlpha(
                    hdc, &tr,
                    light ? RGB(60, 60, 60) : RGB(210, 215, 225),
                    hot ? 140 : 82);
            });
            return true;
        }
        return false;
    }

    // 4. TreeView (navigation sidebar): eliminate grey group boxes + DPI-scaled accent pill
    if (_wcsicmp(themeClass, L"TreeView") == 0) {
        if (iPartId == 0) {
            clearWithClip([]() {});
            return true;
        }
        if (iPartId == 1 /*TVP_TREEITEM*/) {
            if (iStateId == 0 || iStateId == 1 /*TREIS_NORMAL*/ || iStateId == 4 /*TREIS_DISABLED*/) {
                clearWithClip([]() {});
                return true;
            }
            bool isHot = (iStateId == 2 /*TREIS_HOT*/);
            bool isSelected = (iStateId == 3 || iStateId == 5 || iStateId == 6);
            clearWithClip([&]() {
                FillRectWithAlpha(
                    hdc, pRect,
                    light ? RGB(0, 0, 0) : RGB(210, 225, 255),
                    isHot ? 46 : 34);
                if (isSelected) {
                    int h = pRect->bottom - pRect->top;
                    int py = std::min<int>(scalePx(6), h / 4);
                    int padX = scalePx(1);
                    int pillW = scalePx(3);
                    RECT pill = {pRect->left + padX, pRect->top + py, pRect->left + padX + pillW, pRect->bottom - py};
                    FillRectWithAlpha(hdc, &pill, RGB(102, 206, 255), 235);
                }
            });
            return true;
        }
        return false;
    }

    // 5. ItemsView / ListView: transparent background + DPI-scaled selection card w/ accent outline
    if (_wcsicmp(themeClass, L"ItemsView") == 0 || _wcsicmp(themeClass, L"ListView") == 0) {
        if (iPartId == 0) {
            clearWithClip([]() {});
            return true;
        }
        if (iPartId == 1 /*LVP_LISTITEM*/) {
            if (iStateId == 0 || iStateId == 1 /*NORMAL*/ || iStateId == 4 /*DISABLED*/) {
                clearWithClip([]() {});
                return true;
            }
            bool isHot = (iStateId == 2 /*HOT*/);
            bool isSelected = (iStateId == 3 || iStateId == 5 || iStateId == 6);
            clearWithClip([&]() {
                FillRectWithAlpha(
                    hdc, pRect,
                    light ? RGB(0, 0, 0) : RGB(190, 215, 255),
                    isHot ? 40 : 32);
                int bw = scalePx(1);
                if (isSelected && (pRect->right - pRect->left) > bw * 4 && (pRect->bottom - pRect->top) > bw * 4) {
                    COLORREF edgeClr = RGB(130, 200, 255);
                    BYTE edgeAlpha = 195;
                    RECT top    = {pRect->left, pRect->top, pRect->right, pRect->top + bw};
                    RECT bottom = {pRect->left, pRect->bottom - bw, pRect->right, pRect->bottom};
                    RECT left   = {pRect->left, pRect->top + bw, pRect->left + bw, pRect->bottom - bw};
                    RECT right  = {pRect->right - bw, pRect->top + bw, pRect->right, pRect->bottom - bw};
                    FillRectWithAlpha(hdc, &top, edgeClr, edgeAlpha);
                    FillRectWithAlpha(hdc, &bottom, edgeClr, edgeAlpha);
                    FillRectWithAlpha(hdc, &left, edgeClr, edgeAlpha);
                    FillRectWithAlpha(hdc, &right, edgeClr, edgeAlpha);
                }
            });
            return true;
        }
        return false;
    }

    // 6. DirectUI / NavPane / StatusBar / Rebar / CommandModule pane backgrounds
    bool shouldClear = false;
    if ((_wcsicmp(themeClass, L"ExplorerNavPane") == 0 ||
         _wcsicmp(themeClass, L"ExplorerStatusBar") == 0 ||
         _wcsicmp(themeClass, L"Status") == 0 ||
         _wcsicmp(themeClass, L"ProperTree") == 0 ||
         _wcsicmp(themeClass, L"ReadingPane") == 0 ||
         _wcsicmp(themeClass, L"ControlHost") == 0 ||
         _wcsicmp(themeClass, L"CommandModule") == 0 ||
         _wcsicmp(themeClass, L"Rebar") == 0) &&
        (iStateId == 0 && (iPartId == 0 || iPartId == 1 || iPartId == 2 || iPartId == 3 || iPartId == 6))) {
        shouldClear = true;
    }

    if (!shouldClear) return false;

    clearWithClip([]() {});
    return true;
}

HRESULT WINAPI Impl_DrawThemeBackground(
    HTHEME hTheme, HDC hdc, int iPartId, int iStateId, LPCRECT pRect, LPCRECT pClipRect) {
    if (!g_inAlphaText && TryClearThemeBackground(hTheme, hdc, iPartId, iStateId, pRect, pClipRect)) {
        return S_OK;
    }
    return g_origDrawThemeBackground(hTheme, hdc, iPartId, iStateId, pRect, pClipRect);
}

HRESULT WINAPI Impl_DrawThemeBackgroundEx(
    HTHEME hTheme, HDC hdc, int iPartId, int iStateId, LPCRECT pRect, const DTBGOPTS* pOptions) {
    LPCRECT pClip = (pOptions && (pOptions->dwFlags & DTBG_CLIPRECT)) ? &pOptions->rcClip : nullptr;
    if (!g_inAlphaText && TryClearThemeBackground(hTheme, hdc, iPartId, iStateId, pRect, pClip)) {
        return S_OK;
    }
    return g_origDrawThemeBackgroundEx(hTheme, hdc, iPartId, iStateId, pRect, pOptions);
}

HRESULT WINAPI Impl_DrawThemeTextEx(
    HTHEME hTheme, HDC hdc, int iPartId, int iStateId, LPCWSTR pszText,
    int cchText, DWORD dwTextFlags, LPRECT pRect, const DTTOPTS* pOptions) {

    if (g_inAlphaText || !pRect || (dwTextFlags & DT_CALCRECT) ||
        (pOptions && (pOptions->dwFlags & DTT_COMPOSITED)) ||
        !GetGlassDCWnd(hdc)) {
        return g_origDrawThemeTextEx(hTheme, hdc, iPartId, iStateId, pszText, cchText, dwTextFlags, pRect, pOptions);
    }

    BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    BP_PAINTPARAMS bp = {sizeof(bp)};
    bp.dwFlags = BPPF_ERASE | BPPF_NOCLIP;
    bp.pBlendFunction = &blend;

    HDC memDC = nullptr;
    HPAINTBUFFER hpb = BeginBufferedPaint(hdc, pRect, BPBF_TOPDOWNDIB, &bp, &memDC);
    if (!hpb) {
        return g_origDrawThemeTextEx(hTheme, hdc, iPartId, iStateId, pszText, cchText, dwTextFlags, pRect, pOptions);
    }

    DTTOPTS opts{};
    if (pOptions) {
        opts = *pOptions;
    } else {
        opts.dwSize = sizeof(opts);
    }
    opts.dwFlags |= DTT_COMPOSITED;

    g_inAlphaText = true;
    HGDIOBJ prevFont = SelectObject(memDC, GetCurrentObject(hdc, OBJ_FONT));
    HRESULT hr = g_origDrawThemeTextEx(hTheme, memDC, iPartId, iStateId, pszText, cchText, dwTextFlags, pRect, &opts);
    SelectObject(memDC, prevFont);
    g_inAlphaText = false;

    EndBufferedPaint(hpb, SUCCEEDED(hr));
    return hr;
}

// ---------------- Thin POD-only SEH Wrappers (MSVC /EHsc safe) ----------------

HRESULT WINAPI Hook_DwmExtendFrameIntoClientArea(HWND hWnd, const MARGINS* pMarInset) {
    DWORD excCode = 0;
    void* excAddr = nullptr;
    __try {
        return Impl_DwmExtendFrameIntoClientArea(hWnd, pMarInset);
    } __except (CaptureSehException(GetExceptionInformation(), &excCode, &excAddr)) {
        HandleExplorerHookFault(L"Hook_DwmExtendFrameIntoClientArea", excCode, excAddr);
        return g_origDwmExtendFrame ? g_origDwmExtendFrame(hWnd, pMarInset) : E_FAIL;
    }
}

HRESULT WINAPI Hook_DwmSetWindowAttribute(HWND hwnd, DWORD dwAttribute, LPCVOID pvAttribute, DWORD cbAttribute) {
    DWORD excCode = 0;
    void* excAddr = nullptr;
    __try {
        return Impl_DwmSetWindowAttribute(hwnd, dwAttribute, pvAttribute, cbAttribute);
    } __except (CaptureSehException(GetExceptionInformation(), &excCode, &excAddr)) {
        HandleExplorerHookFault(L"Hook_DwmSetWindowAttribute", excCode, excAddr);
        return g_origDwmSetWindowAttr ? g_origDwmSetWindowAttr(hwnd, dwAttribute, pvAttribute, cbAttribute) : E_FAIL;
    }
}

HDC WINAPI Hook_BeginPaint(HWND hWnd, LPPAINTSTRUCT lpPaint) {
    DWORD excCode = 0;
    void* excAddr = nullptr;
    __try {
        return Impl_BeginPaint(hWnd, lpPaint);
    } __except (CaptureSehException(GetExceptionInformation(), &excCode, &excAddr)) {
        HandleExplorerHookFault(L"Hook_BeginPaint", excCode, excAddr);
        return g_origBeginPaint ? g_origBeginPaint(hWnd, lpPaint) : nullptr;
    }
}

BOOL WINAPI Hook_EndPaint(HWND hWnd, const PAINTSTRUCT* lpPaint) {
    DWORD excCode = 0;
    void* excAddr = nullptr;
    __try {
        return Impl_EndPaint(hWnd, lpPaint);
    } __except (CaptureSehException(GetExceptionInformation(), &excCode, &excAddr)) {
        HandleExplorerHookFault(L"Hook_EndPaint", excCode, excAddr);
        return g_origEndPaint ? g_origEndPaint(hWnd, lpPaint) : FALSE;
    }
}

HDC WINAPI Hook_CreateCompatibleDC(HDC hdc) {
    DWORD excCode = 0;
    void* excAddr = nullptr;
    __try {
        return Impl_CreateCompatibleDC(hdc);
    } __except (CaptureSehException(GetExceptionInformation(), &excCode, &excAddr)) {
        HandleExplorerHookFault(L"Hook_CreateCompatibleDC", excCode, excAddr);
        return g_origCreateCompatibleDC ? g_origCreateCompatibleDC(hdc) : nullptr;
    }
}

BOOL WINAPI Hook_DeleteDC(HDC hdc) {
    DWORD excCode = 0;
    void* excAddr = nullptr;
    __try {
        return Impl_DeleteDC(hdc);
    } __except (CaptureSehException(GetExceptionInformation(), &excCode, &excAddr)) {
        HandleExplorerHookFault(L"Hook_DeleteDC", excCode, excAddr);
        return g_origDeleteDC ? g_origDeleteDC(hdc) : FALSE;
    }
}

int WINAPI Hook_FillRect(HDC hDC, const RECT* lprc, HBRUSH hbr) {
    DWORD excCode = 0;
    void* excAddr = nullptr;
    __try {
        return Impl_FillRect(hDC, lprc, hbr);
    } __except (CaptureSehException(GetExceptionInformation(), &excCode, &excAddr)) {
        HandleExplorerHookFault(L"Hook_FillRect", excCode, excAddr);
        return g_origFillRect ? g_origFillRect(hDC, lprc, hbr) : 0;
    }
}

BOOL WINAPI Hook_PatBlt(HDC hdc, int x, int y, int w, int h, DWORD rop) {
    DWORD excCode = 0;
    void* excAddr = nullptr;
    __try {
        return Impl_PatBlt(hdc, x, y, w, h, rop);
    } __except (CaptureSehException(GetExceptionInformation(), &excCode, &excAddr)) {
        HandleExplorerHookFault(L"Hook_PatBlt", excCode, excAddr);
        return g_origPatBlt ? g_origPatBlt(hdc, x, y, w, h, rop) : FALSE;
    }
}

BOOL WINAPI Hook_ExtTextOutW(
    HDC hdc, int x, int y, UINT options, const RECT* lprect,
    LPCWSTR lpString, UINT c, const INT* lpDx) {
    DWORD excCode = 0;
    void* excAddr = nullptr;
    __try {
        return Impl_ExtTextOutW(hdc, x, y, options, lprect, lpString, c, lpDx);
    } __except (CaptureSehException(GetExceptionInformation(), &excCode, &excAddr)) {
        HandleExplorerHookFault(L"Hook_ExtTextOutW", excCode, excAddr);
        return g_origExtTextOutW ? g_origExtTextOutW(hdc, x, y, options, lprect, lpString, c, lpDx) : FALSE;
    }
}

int WINAPI Hook_DrawTextW(HDC hdc, LPCWSTR lpchText, int cchText, LPRECT lprc, UINT format) {
    DWORD excCode = 0;
    void* excAddr = nullptr;
    __try {
        return Impl_DrawTextW(hdc, lpchText, cchText, lprc, format);
    } __except (CaptureSehException(GetExceptionInformation(), &excCode, &excAddr)) {
        HandleExplorerHookFault(L"Hook_DrawTextW", excCode, excAddr);
        return g_origDrawTextW ? g_origDrawTextW(hdc, lpchText, cchText, lprc, format) : 0;
    }
}

HRESULT WINAPI Hook_DrawThemeBackground(
    HTHEME hTheme, HDC hdc, int iPartId, int iStateId, LPCRECT pRect, LPCRECT pClipRect) {
    DWORD excCode = 0;
    void* excAddr = nullptr;
    __try {
        return Impl_DrawThemeBackground(hTheme, hdc, iPartId, iStateId, pRect, pClipRect);
    } __except (CaptureSehException(GetExceptionInformation(), &excCode, &excAddr)) {
        HandleExplorerHookFault(L"Hook_DrawThemeBackground", excCode, excAddr);
        return g_origDrawThemeBackground ? g_origDrawThemeBackground(hTheme, hdc, iPartId, iStateId, pRect, pClipRect) : E_FAIL;
    }
}

HRESULT WINAPI Hook_DrawThemeBackgroundEx(
    HTHEME hTheme, HDC hdc, int iPartId, int iStateId, LPCRECT pRect, const DTBGOPTS* pOptions) {
    DWORD excCode = 0;
    void* excAddr = nullptr;
    __try {
        return Impl_DrawThemeBackgroundEx(hTheme, hdc, iPartId, iStateId, pRect, pOptions);
    } __except (CaptureSehException(GetExceptionInformation(), &excCode, &excAddr)) {
        HandleExplorerHookFault(L"Hook_DrawThemeBackgroundEx", excCode, excAddr);
        return g_origDrawThemeBackgroundEx ? g_origDrawThemeBackgroundEx(hTheme, hdc, iPartId, iStateId, pRect, pOptions) : E_FAIL;
    }
}

HRESULT WINAPI Hook_DrawThemeTextEx(
    HTHEME hTheme, HDC hdc, int iPartId, int iStateId, LPCWSTR pszText,
    int cchText, DWORD dwTextFlags, LPRECT pRect, const DTTOPTS* pOptions) {
    DWORD excCode = 0;
    void* excAddr = nullptr;
    __try {
        return Impl_DrawThemeTextEx(hTheme, hdc, iPartId, iStateId, pszText, cchText, dwTextFlags, pRect, pOptions);
    } __except (CaptureSehException(GetExceptionInformation(), &excCode, &excAddr)) {
        HandleExplorerHookFault(L"Hook_DrawThemeTextEx", excCode, excAddr);
        return g_origDrawThemeTextEx ? g_origDrawThemeTextEx(hTheme, hdc, iPartId, iStateId, pszText, cchText, dwTextFlags, pRect, pOptions) : E_FAIL;
    }
}

void EnsureHooksInstalled() {
    if (!g_origDwmExtendFrame) {
        HMODULE dwm = GetModuleHandleW(L"dwmapi.dll");
        if (!dwm) dwm = LoadLibraryW(L"dwmapi.dll");
        HMODULE user = GetModuleHandleW(L"user32.dll");
        HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
        HMODULE uxt = GetModuleHandleW(L"uxtheme.dll");
        if (!uxt) uxt = LoadLibraryW(L"uxtheme.dll");

        if (dwm) {
            g_origDwmExtendFrame   = reinterpret_cast<decltype(g_origDwmExtendFrame)>(GetProcAddress(dwm, "DwmExtendFrameIntoClientArea"));
            g_origDwmSetWindowAttr = reinterpret_cast<decltype(g_origDwmSetWindowAttr)>(GetProcAddress(dwm, "DwmSetWindowAttribute"));
        }
        if (user) {
            g_origBeginPaint = reinterpret_cast<decltype(g_origBeginPaint)>(GetProcAddress(user, "BeginPaint"));
            g_origEndPaint   = reinterpret_cast<decltype(g_origEndPaint)>(GetProcAddress(user, "EndPaint"));
            g_origFillRect   = reinterpret_cast<decltype(g_origFillRect)>(GetProcAddress(user, "FillRect"));
            g_origDrawTextW  = reinterpret_cast<decltype(g_origDrawTextW)>(GetProcAddress(user, "DrawTextW"));
        }
        if (gdi) {
            g_origCreateCompatibleDC = reinterpret_cast<decltype(g_origCreateCompatibleDC)>(GetProcAddress(gdi, "CreateCompatibleDC"));
            g_origDeleteDC           = reinterpret_cast<decltype(g_origDeleteDC)>(GetProcAddress(gdi, "DeleteDC"));
            g_origPatBlt             = reinterpret_cast<decltype(g_origPatBlt)>(GetProcAddress(gdi, "PatBlt"));
            g_origExtTextOutW        = reinterpret_cast<decltype(g_origExtTextOutW)>(GetProcAddress(gdi, "ExtTextOutW"));
        }
        if (uxt) {
            g_origDrawThemeBackground   = reinterpret_cast<decltype(g_origDrawThemeBackground)>(GetProcAddress(uxt, "DrawThemeBackground"));
            g_origDrawThemeBackgroundEx = reinterpret_cast<decltype(g_origDrawThemeBackgroundEx)>(GetProcAddress(uxt, "DrawThemeBackgroundEx"));
            g_origDrawThemeTextEx       = reinterpret_cast<decltype(g_origDrawThemeTextEx)>(GetProcAddress(uxt, "DrawThemeTextEx"));
            g_pGetThemeClass            = reinterpret_cast<FnGetThemeClass>(GetProcAddress(uxt, MAKEINTRESOURCEA(74)));
        }

        // PDB-free live self-test for uxtheme.dll ordinal 74 (GetThemeClass)
        if (g_ordinal74Status.load(std::memory_order_relaxed) == static_cast<int>(Ordinal74Status::Untested)) {
            bool ok = false;
            if (g_pGetThemeClass) {
                const wchar_t* testClasses[] = {L"Header", L"TreeView"};
                for (const wchar_t* cls : testClasses) {
                    HTHEME ht = OpenThemeData(nullptr, cls);
                    if (!ht) continue;
                    wchar_t outCls[64]{};
                    if (VerifyOrdinal74Safe(g_pGetThemeClass, ht, outCls, ARRAYSIZE(outCls)) &&
                        wcsstr(outCls, cls) != nullptr) {
                        ok = true;
                    }
                    CloseThemeData(ht);
                    break;
                }
            }
            if (ok) {
                g_ordinal74Status.store(static_cast<int>(Ordinal74Status::Passed), std::memory_order_release);
            } else {
                g_pGetThemeClass = nullptr;
                g_ordinal74Status.store(static_cast<int>(Ordinal74Status::Failed), std::memory_order_release);
                LogDiagEvent(L"WARN", L"ExplorerModule", L"uxtheme ordinal 74 self-test failed; custom theme clearing disabled safely");
            }
        }
    }

    std::vector<IatHookSpec> specs = {
        {"DwmExtendFrameIntoClientArea", reinterpret_cast<void*>(g_origDwmExtendFrame),        reinterpret_cast<void*>(&Hook_DwmExtendFrameIntoClientArea)},
        {"DwmSetWindowAttribute",        reinterpret_cast<void*>(g_origDwmSetWindowAttr),      reinterpret_cast<void*>(&Hook_DwmSetWindowAttribute)},
        {"BeginPaint",                   reinterpret_cast<void*>(g_origBeginPaint),            reinterpret_cast<void*>(&Hook_BeginPaint)},
        {"EndPaint",                     reinterpret_cast<void*>(g_origEndPaint),              reinterpret_cast<void*>(&Hook_EndPaint)},
        {"CreateCompatibleDC",           reinterpret_cast<void*>(g_origCreateCompatibleDC),    reinterpret_cast<void*>(&Hook_CreateCompatibleDC)},
        {"DeleteDC",                     reinterpret_cast<void*>(g_origDeleteDC),              reinterpret_cast<void*>(&Hook_DeleteDC)},
        {"FillRect",                     reinterpret_cast<void*>(g_origFillRect),              reinterpret_cast<void*>(&Hook_FillRect)},
        {"PatBlt",                       reinterpret_cast<void*>(g_origPatBlt),                reinterpret_cast<void*>(&Hook_PatBlt)},
        {"ExtTextOutW",                  reinterpret_cast<void*>(g_origExtTextOutW),           reinterpret_cast<void*>(&Hook_ExtTextOutW)},
        {"DrawTextW",                    reinterpret_cast<void*>(g_origDrawTextW),             reinterpret_cast<void*>(&Hook_DrawTextW)},
        {"DrawThemeBackground",          reinterpret_cast<void*>(g_origDrawThemeBackground),   reinterpret_cast<void*>(&Hook_DrawThemeBackground)},
        {"DrawThemeBackgroundEx",        reinterpret_cast<void*>(g_origDrawThemeBackgroundEx), reinterpret_cast<void*>(&Hook_DrawThemeBackgroundEx)},
        {"DrawThemeTextEx",              reinterpret_cast<void*>(g_origDrawThemeTextEx),       reinterpret_cast<void*>(&Hook_DrawThemeTextEx)},
    };

    EnsureExplorerIatHooks(specs);
    g_hooksInstalled.store(true, std::memory_order_release);
}

void ApplyBackdropToCabinet(HWND hwnd) {
    if (!IsCabinetWClassWindow(hwnd)) return;
    if (!g_explorerActive.load(std::memory_order_acquire)) return;

    bool isLight = ReadAppsUseLightTheme();
    g_isLightTheme.store(isLight, std::memory_order_relaxed);
    if (!isLight) {
        RefreshDarkModeBackgroundColors();
    }

    EnsureHooksInstalled();
    RegisterGlassCabinet(hwnd);

    ExplorerXamlTap::Instance().SetActive(true, isLight);

    if (g_origDwmSetWindowAttr && g_origDwmExtendFrame) {
        BOOL dark = isLight ? FALSE : TRUE;
        g_origDwmSetWindowAttr(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));

        MARGINS fullGlass = {-1, -1, -1, -1};
        g_origDwmExtendFrame(hwnd, &fullGlass);

        // DWMSBT_NONE (1) disables Windows 11's milky System Acrylic so ACCENT_ENABLE_ACRYLICBLURBEHIND
        // renders sleek, deep, vibrant frosted glass cleanly.
        int noneBackdrop = DWMSBT_NONE;
        g_origDwmSetWindowAttr(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &noneBackdrop, sizeof(noneBackdrop));

        SetAccentBlurBehind(hwnd, true, isLight);
        SetTreeViewsBkColor(hwnd, false, isLight);

        // Two-stage one-shot settle reapply after WinUI 3 finishes initial activation & island creation
        std::thread([hwnd, isLight]() {
            Sleep(350);
            if (!g_explorerActive.load(std::memory_order_acquire) || !IsWindow(hwnd)) return;
            if (IsGlassCabinet(hwnd)) {
                if (g_origDwmSetWindowAttr && g_origDwmExtendFrame) {
                    MARGINS fg = {-1, -1, -1, -1};
                    g_origDwmExtendFrame(hwnd, &fg);
                    int nb = DWMSBT_NONE;
                    g_origDwmSetWindowAttr(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &nb, sizeof(nb));
                    SetAccentBlurBehind(hwnd, true, isLight);
                }
                SetTreeViewsBkColor(hwnd, false, isLight);
                ExplorerXamlTap::Instance().TryAttachWinUI3TapAsync();
            }
            Sleep(700);
            if (g_explorerActive.load(std::memory_order_acquire) && IsWindow(hwnd)) {
                ExplorerXamlTap::Instance().TryAttachWinUI3TapAsync();
            }
        }).detach();
    }

    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_FRAME);
}

void RestoreCabinet(HWND hwnd) {
    UnregisterGlassCabinet(hwnd);
    if (!hwnd || !IsWindow(hwnd)) return;
    SetTreeViewsBkColor(hwnd, true, false);
    SetAccentBlurBehind(hwnd, false, false);
    if (g_origDwmExtendFrame && g_origDwmSetWindowAttr) {
        MARGINS defMargins = {0, 0, 0, 0};
        g_origDwmExtendFrame(hwnd, &defMargins);
        int tabbed = DWMSBT_TABBEDWINDOW;
        g_origDwmSetWindowAttr(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &tabbed, sizeof(tabbed));
        COLORREF defBorder = 0xFFFFFFFF; // DWMWA_COLOR_DEFAULT
        g_origDwmSetWindowAttr(hwnd, 34 /*DWMWA_BORDER_COLOR*/, &defBorder, sizeof(defBorder));
    }
    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_FRAME);
}

using FnInitializeXamlDiagnosticsEx = HRESULT(WINAPI*)(
    LPCWSTR endPointName,
    DWORD pid,
    LPCWSTR wszDllXamlDiagnostics,
    LPCWSTR wszTAPDllName,
    CLSID tapClsid,
    LPCWSTR wszInitializationData);

constexpr LPCWSTR kExplorerIpcClass = L"Sweetsight_ExplorerIPC_Wnd";

bool IsExplorerProcessPid(DWORD pid) {
    if (!pid) return false;
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return false;
    wchar_t path[MAX_PATH]{};
    DWORD len = MAX_PATH;
    bool ok = QueryFullProcessImageNameW(hProc, 0, path, &len) != FALSE;
    CloseHandle(hProc);
    if (!ok || len < 12) return false;
    const wchar_t* base = path;
    for (const wchar_t* p = path; *p; ++p) {
        if (*p == L'\\' || *p == L'/') base = p + 1;
    }
    return _wcsicmp(base, L"explorer.exe") == 0;
}

std::wstring FindModulePathInProcess(DWORD pid, const wchar_t* moduleName) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE) return {};
    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    std::wstring found;
    if (Module32FirstW(snap, &me)) {
        do {
            if (_wcsicmp(me.szModule, moduleName) == 0) {
                found = me.szExePath;
                break;
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return found;
}

std::wstring GetSweetsightDataDir() {
    wchar_t localAppData[MAX_PATH]{};
    std::wstring dir;
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, localAppData))) {
        dir = std::wstring(localAppData) + L"\\Sweetsight";
    } else {
        wchar_t tempPath[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tempPath);
        dir = std::wstring(tempPath) + L"Sweetsight";
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

void EnumerateSessionCabinets(std::vector<std::pair<HWND, DWORD>>& out) {
    struct Ctx {
        std::vector<std::pair<HWND, DWORD>>* list;
    } ctx{&out};

    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        if (IsCabinetWClassWindow(hwnd)) {
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            c->list->emplace_back(hwnd, pid);
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
}

bool IsExplorerXamlBridgeWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, 64) == 0) return false;
    return _wcsicmp(cls, L"Microsoft.UI.Content.DesktopChildSiteBridge") == 0 ||
           _wcsicmp(cls, L"FileExplorer_FolderViewIsland") == 0;
}

HWND FindExplorerIpcForPid(DWORD targetPid) {
    if (!targetPid) return nullptr;
    HWND prev = nullptr;
    while ((prev = FindWindowExW(HWND_MESSAGE, prev, kExplorerIpcClass, nullptr)) != nullptr) {
        DWORD pid = 0;
        GetWindowThreadProcessId(prev, &pid);
        if (pid == targetPid) return prev;
    }
    return nullptr;
}

void ForwardCommandToOtherExplorerPids(SweetsightCmd cmd) {
    if (!g_cmdMsg) return;
    DWORD selfPid = GetCurrentProcessId();
    HWND prev = nullptr;
    while ((prev = FindWindowExW(HWND_MESSAGE, prev, kExplorerIpcClass, nullptr)) != nullptr) {
        DWORD pid = 0;
        GetWindowThreadProcessId(prev, &pid);
        if (pid != 0 && pid != selfPid) {
            DWORD_PTR res = 0;
            SendMessageTimeoutW(prev, g_cmdMsg, static_cast<WPARAM>(cmd), 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 1500, &res);
        }
    }
}

class ExplorerControllerImpl {
public:
    static ExplorerControllerImpl& Instance() {
        static ExplorerControllerImpl s_inst;
        return s_inst;
    }

    void Start() {
        try {
            if (CircuitBreaker_IsSafeMode() || CircuitBreaker_IsExplorerDisabled() || g_explorerFaulted.load(std::memory_order_acquire)) {
                return;
            }
            InitAlphaLuts();
            CreateAlphaBrush();
            g_explorerActive.store(true, std::memory_order_release);

            if (!m_threadStarted.exchange(true, std::memory_order_acq_rel)) {
                std::thread([this]() { WorkerThreadMain(); }).detach();
            } else {
                if (DWORD tid = m_threadId.load(std::memory_order_acquire)) {
                    PostThreadMessageW(tid, kWmRefreshAll, 0, 0);
                }
                ForwardCommandToOtherExplorerPids(SS_CMD_REFRESH);
            }
        } catch (...) {}
    }

    void Refresh() {
        if (!g_explorerActive.load(std::memory_order_acquire)) return;
        if (DWORD tid = m_threadId.load(std::memory_order_acquire)) {
            PostThreadMessageW(tid, kWmRefreshAll, 0, 0);
        }
        ForwardCommandToOtherExplorerPids(SS_CMD_REFRESH);
    }

    void Restore() {
        try {
            g_explorerActive.store(false, std::memory_order_release);
            ExplorerXamlTap::Instance().SetActive(false, g_isLightTheme.load());

            ForwardCommandToOtherExplorerPids(SS_CMD_RESTORE);

            std::vector<HWND> toRestore;
            {
                AcquireSRWLockExclusive(&g_cabinetLock);
                toRestore.assign(g_everStyledCabinets.begin(), g_everStyledCabinets.end());
                g_everStyledCabinets.clear();
                g_glassCabinetCount.store(0, std::memory_order_release);
                g_glassThreadCount.store(0, std::memory_order_release);
                ReleaseSRWLockExclusive(&g_cabinetLock);
            }

            for (HWND hwnd : toRestore) {
                RestoreCabinet(hwnd);
            }

            UninstallAllIatHooks();
            g_hooksInstalled.store(false, std::memory_order_release);
        } catch (...) {}
    }

    void AppendSelfDump(std::wofstream& out) {
        int ordStatus = g_ordinal74Status.load(std::memory_order_relaxed);
        const wchar_t* ordStr = (ordStatus == static_cast<int>(Ordinal74Status::Passed)) ? L"PASS" :
                                (ordStatus == static_cast<int>(Ordinal74Status::Failed)) ? L"FAIL" : L"UNTESTED";
        out << L"\n=== Sweetsight File Explorer Diagnostics (PID=" << GetCurrentProcessId() << L") ===\n";
        out << L"ExplorerActive=" << (g_explorerActive.load() ? 1 : 0)
            << L" ExplorerDisabled=" << (CircuitBreaker_IsExplorerDisabled() ? 1 : 0)
            << L" LightTheme=" << (g_isLightTheme.load() ? 1 : 0)
            << L" GlassCabinets=" << g_glassCabinetCount.load()
            << L" Ordinal74SelfTest=" << ordStr
            << L" BackdropMode=" << (g_usingSwcaFallback.load() ? L"DWMSBT_Fallback" : L"SWCA_Acrylic")
            << L" IatHooksInstalled=" << (g_hooksInstalled.load() ? 1 : 0)
            << L" IatPatchedModules=" << GetPatchedIatModuleCount()
            << L" IatPatchedSlots=" << GetPatchedIatSlotCount()
            << L" LastCrossPid=" << m_lastCrossPid.load()
            << L" LastCrossHr=0x" << std::hex << m_lastCrossHr.load() << std::dec << L"\n";

        AcquireSRWLockShared(&g_cabinetLock);
        size_t n = g_glassCabinetCount.load(std::memory_order_relaxed);
        for (size_t i = 0; i < n; ++i) {
            HWND h = g_glassCabinets[i];
            RECT rc{};
            GetWindowRect(h, &rc);
            out << L"  Cabinet HWND=0x" << std::hex << reinterpret_cast<uintptr_t>(h) << std::dec
                << L" Rect=(" << rc.left << L"," << rc.top << L"," << rc.right << L"," << rc.bottom << L")\n";
        }
        ReleaseSRWLockShared(&g_cabinetLock);

        ExplorerXamlTap::Instance().AppendDump(out);
    }

    void AppendDump(std::wofstream& out) {
        AppendSelfDump(out);
        ForwardCommandToOtherExplorerPids(SS_CMD_DUMP);

        std::wstring dir = GetSweetsightDataDir();
        WIN32_FIND_DATAW fd{};
        std::wstring pattern = dir + L"\\explorer_dump_*.txt";
        HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
        if (hFind != INVALID_HANDLE_VALUE) {
            do {
                std::wstring path = dir + L"\\" + fd.cFileName;
                std::wifstream in(path);
                if (in.is_open()) {
                    out << in.rdbuf();
                    in.close();
                }
                DeleteFileW(path.c_str());
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
        }
    }

private:
    ExplorerControllerImpl() = default;

    void NotifyOrInjectExplorerProcessAsync(DWORD targetPid) {
        if (!targetPid || targetPid == GetCurrentProcessId()) return;

        // If target explorer.exe already hosts Sweetsight, trigger a local refresh & endpoint scan!
        if (HWND ipc = FindExplorerIpcForPid(targetPid)) {
            if (g_cmdMsg) {
                PostMessageW(ipc, g_cmdMsg, static_cast<WPARAM>(SS_CMD_REFRESH), 0);
            }
            return;
        }

        {
            std::lock_guard<std::mutex> lock(m_injectMutex);
            // If no IPC window exists yet, allow re-injecting in case a prior PID died & was recycled
            m_injectedPids.erase(targetPid);
            if (!IsExplorerProcessPid(targetPid)) return;
            m_injectedPids.insert(targetPid);
        }

        std::thread([this, targetPid]() {
            wchar_t selfDll[MAX_PATH]{};
            if (GetModuleFileNameW(g_module, selfDll, MAX_PATH) == 0) return;

            std::wstring udkPath;
            for (int i = 0; i < 15; ++i) {
                udkPath = FindModulePathInProcess(targetPid, L"Microsoft.Internal.FrameworkUdk.dll");
                if (!udkPath.empty()) break;
                Sleep(150);
            }
            if (udkPath.empty()) {
                m_lastCrossPid.store(targetPid, std::memory_order_relaxed);
                m_lastCrossHr.store(HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND), std::memory_order_release);
                return;
            }

            static std::mutex s_udkMutex;
            static HMODULE s_hUdk = nullptr;
            static FnInitializeXamlDiagnosticsEx s_fnInit = nullptr;
            {
                std::lock_guard<std::mutex> lock(s_udkMutex);
                if (!s_hUdk) {
                    s_hUdk = LoadLibraryExW(udkPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
                    if (s_hUdk) {
                        s_fnInit = reinterpret_cast<FnInitializeXamlDiagnosticsEx>(
                            GetProcAddress(s_hUdk, "InitializeXamlDiagnosticsEx"));
                    }
                }
            }
            if (!s_fnInit) {
                m_lastCrossPid.store(targetPid, std::memory_order_relaxed);
                m_lastCrossHr.store(E_FAIL, std::memory_order_release);
                return;
            }

            HRESULT hr = E_FAIL;
            for (int retry = 0; retry < 10; ++retry) {
                if (FindExplorerIpcForPid(targetPid)) {
                    hr = S_OK;
                    break;
                }
                for (int i = 1; i <= 128; ++i) {
                    std::wstring ep = L"WinUIVisualDiagConnection" + std::to_wstring(i);
                    hr = s_fnInit(ep.c_str(), targetPid, L"", selfDll, CLSID_SweetsightExplorerTap, L"");
                    if (hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) {
                        continue;
                    }
                    if (SUCCEEDED(hr)) {
                        break;
                    }
                }
                if (SUCCEEDED(hr)) break;
                Sleep(150);
            }

            m_lastCrossPid.store(targetPid, std::memory_order_relaxed);
            m_lastCrossHr.store(hr, std::memory_order_release);
        }).detach();
    }

    static LRESULT CALLBACK IpcWndProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
        if (uMsg == g_cmdMsg && g_cmdMsg != 0) {
            switch (wParam) {
            case SS_CMD_RESTORE:
                ExplorerControllerImpl::Instance().Restore();
                return 1;
            case SS_CMD_REFRESH:
                ExplorerControllerImpl::Instance().Refresh();
                return 1;
            case SS_CMD_DUMP: {
                std::wstring path = GetSweetsightDataDir() + L"\\explorer_dump_" +
                                    std::to_wstring(GetCurrentProcessId()) + L".txt";
                std::wofstream out(path, std::ios::trunc);
                if (out.is_open()) {
                    ExplorerControllerImpl::Instance().AppendSelfDump(out);
                    out.flush();
                }
                return 1;
            }
            default:
                break;
            }
        }
        return DefWindowProcW(hwnd, uMsg, wParam, lParam);
    }

    static void CALLBACK WinEventProc(
        HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject, LONG idChild, DWORD, DWORD) {
        if (!g_explorerActive.load(std::memory_order_relaxed)) return;
        if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF || !hwnd) return;

        if (event == EVENT_OBJECT_DESTROY) {
            if (IsGlassCabinet(hwnd)) {
                UnregisterGlassCabinet(hwnd);
            }
            return;
        }

        if (event == EVENT_OBJECT_CREATE || event == EVENT_OBJECT_SHOW) {
            if (IsCabinetWClassWindow(hwnd)) {
                DWORD pid = 0;
                GetWindowThreadProcessId(hwnd, &pid);
                if (pid == GetCurrentProcessId()) {
                    ApplyBackdropToCabinet(hwnd);
                } else if (pid != 0) {
                    ExplorerControllerImpl::Instance().NotifyOrInjectExplorerProcessAsync(pid);
                }
                return;
            }
            if (IsExplorerXamlBridgeWindow(hwnd)) {
                HWND root = GetAncestor(hwnd, GA_ROOT);
                if (root && IsCabinetWClassWindow(root)) {
                    DWORD pid = 0;
                    GetWindowThreadProcessId(root, &pid);
                    if (pid == GetCurrentProcessId()) {
                        if (!IsGlassCabinet(root)) {
                            ApplyBackdropToCabinet(root);
                        } else {
                            ExplorerXamlTap::Instance().TryAttachWinUI3TapAsync();
                        }
                    } else if (pid != 0) {
                        ExplorerControllerImpl::Instance().NotifyOrInjectExplorerProcessAsync(pid);
                    }
                }
            }
        }
    }

    void WorkerThreadMain() {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        DWORD tid = GetCurrentThreadId();
        m_threadId.store(tid, std::memory_order_release);
        g_explorerWorkerTid.store(tid, std::memory_order_release);

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = IpcWndProc;
        wc.hInstance = g_module;
        wc.lpszClassName = kExplorerIpcClass;
        RegisterClassExW(&wc);
        HWND ipcHwnd = CreateWindowExW(
            0, kExplorerIpcClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, g_module, nullptr);

        DWORD selfPid = GetCurrentProcessId();
        HWND trayHwnd = FindWindowW(L"Shell_TrayWnd", nullptr);
        DWORD trayPid = 0;
        if (trayHwnd) GetWindowThreadProcessId(trayHwnd, &trayPid);
        bool isShellProcess = (trayPid == selfPid);

        HWINEVENTHOOK hHook = SetWinEventHook(
            EVENT_OBJECT_CREATE, EVENT_OBJECT_SHOW,
            nullptr, WinEventProc,
            isShellProcess ? 0 : selfPid, 0,
            WINEVENT_OUTOFCONTEXT);
        HWINEVENTHOOK hDestroyHook = SetWinEventHook(
            EVENT_OBJECT_DESTROY, EVENT_OBJECT_DESTROY,
            nullptr, WinEventProc,
            GetCurrentProcessId(), 0,
            WINEVENT_OUTOFCONTEXT);

        auto applyExisting = [this]() {
            if (!g_explorerActive.load(std::memory_order_acquire)) return;
            DWORD selfPid = GetCurrentProcessId();
            std::vector<std::pair<HWND, DWORD>> list;
            EnumerateSessionCabinets(list);
            for (const auto& item : list) {
                if (item.second == selfPid) {
                    ApplyBackdropToCabinet(item.first);
                } else if (item.second != 0) {
                    NotifyOrInjectExplorerProcessAsync(item.second);
                }
            }
            ExplorerXamlTap::Instance().TryAttachWinUI3TapAsync();
        };

        applyExisting();

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (msg.message == kWmRefreshAll) {
                applyExisting();
            } else if (msg.message == kWmRestoreAll) {
                Restore();
            } else if (msg.message == kWmApplyCabinet && msg.hwnd) {
                ApplyBackdropToCabinet(msg.hwnd);
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        if (hHook) UnhookWinEvent(hHook);
        if (hDestroyHook) UnhookWinEvent(hDestroyHook);
        if (ipcHwnd) DestroyWindow(ipcHwnd);
        UnregisterClassW(kExplorerIpcClass, g_module);
        CoUninitialize();
    }

    std::atomic<bool> m_threadStarted{false};
    std::atomic<DWORD> m_threadId{0};
    std::mutex m_injectMutex;
    std::unordered_set<DWORD> m_injectedPids;
    std::atomic<DWORD> m_lastCrossPid{0};
    std::atomic<HRESULT> m_lastCrossHr{S_OK};
};

} // namespace

ExplorerController& ExplorerController::Instance() {
    static ExplorerController s_inst;
    return s_inst;
}

void ExplorerController::Start() {
    ExplorerControllerImpl::Instance().Start();
}

void ExplorerController::Refresh() {
    ExplorerControllerImpl::Instance().Refresh();
}

void ExplorerController::Restore() {
    ExplorerControllerImpl::Instance().Restore();
}

void ExplorerController::AppendDump(std::wofstream& out) {
    ExplorerControllerImpl::Instance().AppendDump(out);
}
