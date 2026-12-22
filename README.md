# Sweetsight

An ultra-lightweight, hardened, 100% native C++20 / WinRT **Liquid Glass** enhancement for **Windows 11** (`24H2` / `26H2`), bringing full frosted-glass translucency to both the **Taskbar** and **File Explorer** directly inside `explorer.exe` — with **zero background `.exe` processes** and **zero third-party tools** (no Windhawk, TranslucentTB, or ExplorerBlurMica binaries).

---

## Features

### 1. Liquid Glass Taskbar
- **True Click-Through Transparency:** Collapses the stock opaque taskbar backdrop and applies a dynamic `SetWindowRgn` mask around the icon dock and system tray pills so empty space passes clicks straight through to windows underneath.
- **Frosted Glass Pills:** Wraps the centered app dock and system tray in soft, rounded frosted-glass pills.
- **Native 165 Hz GPU Auto-Hide:** Uses Windows Composition (`ElementCompositionPreview` + `Vector3KeyFrameAnimation`) for fluid, monitor-refresh-rate reveal/hide animations, paired with a dedicated `THREAD_PRIORITY_ABOVE_NORMAL` `WH_MOUSE_LL` edge-hover detector.
- **Multi-Monitor & Mixed-DPI Hardened:** Supports up to 8 monitors with equal-width tray disambiguation (`assignedTrays` + `RasterizationScale` + system-tray affinity), per-HWND DIP height tracking (`m_trayDipH`), instant `WM_DISPLAYCHANGE` / `WM_DPICHANGED` hot-plug recovery, `WM_NCDESTROY` cleanup, and per-HWND fault isolation (`m_faultedTrays`).
- **Zero-Delay Startup:** Uses Task Scheduler (`AtLogOn PT0S`, Priority 4 + `Winlogon` Event 1002) and `Explorer\Serialize` zero-delay tuning so Sweetsight attaches the instant `explorer.exe` creates the shell.

### 2. Liquid Glass File Explorer (`CabinetWClass`)
- **Seamless Translucent Windows-Grade Glass (`AccentBlurBehind`):** Pairs `DwmExtendFrameIntoClientArea(-1)` and `DWMWA_SYSTEMBACKDROP_TYPE = DWMSBT_NONE` with `DwmEnableBlurBehindWindow` + `SetWindowCompositionAttribute(ACCENT_ENABLE_ACRYLICBLURBEHIND)` (`#261A1818` dark / `#38FAF6F2` light), rounded corners, and a subtle glass edge so wallpapers and behind-window pages glow seamlessly from tab bar to status bar.
- **Multi-Window WinUI 3 XAML TAP:** Attaches an in-process `<xamlom.h>` Diagnostics TAP (`Microsoft.Internal.FrameworkUdk.dll`) using `thread_local` brush caches across every File Explorer window/tab — clearing opaque chrome across the tab bar, address bar, command bar, Home, Gallery, and Details pane while rendering whisper-thin translucent glass capsules around the active tab, address bar, and search box.
- **CFG/XFG-Safe DirectUI & DPI-Scaled Theme Rendering:** Uses a minimal, `/guard:cf`-compiled PE IAT patcher (zero inline machine-code patching) scoped strictly to File Explorer Win32/DirectUI DLLs — eliminating sidebar grey boxes (`SysTreeView32`), rendering floating column headers (`Header` / `ItemsView::Header`), DPI-scaled 1px glass pane hairlines (`PreviewPane`), translucent overlay scrollbars (`ScrollBar`), and glass selection cards with accent indicators while preserving crisp ClearType text alpha via `BeginBufferedPaint`.
- **Event-Driven ~0% Idle Overhead:** Tracks `CabinetWClass` windows with `SetWinEventHook` — measured **`0.000%` idle CPU** on `explorer.exe` (5s idle, 20 logical cores) with **0 persistent `.exe` processes**.

### 3. Stability & Safety Architecture (v2.0)
- **Zero-Process Crash-Loop Circuit Breaker:** Backed purely by `HKCU\Software\Sweetsight` (no watchdog `.exe`). Automatically trips `SafeMode=1` if 2 rapid failed startups occur within 30 seconds before the 10-second healthy confirmation timer clears `PendingHealth`. Supports **Windows Safe Mode** (`SM_CLEANBOOT`) auto-skip and holding **Left Shift** (`VK_LSHIFT`) at logon for instant emergency bypass.
- **Per-Module Fault Isolation:** If a File Explorer IAT hook or WinUI 3 TAP callback hits an SEH exception, Sweetsight catches it at the boundary, unhooks File Explorer cleanly, sets `DisableExplorer=1`, and leaves the **Taskbar** running uninterrupted.
- **Zero-Overhead Error-Only Diagnostics:** Writes to `%LOCALAPPDATA%\Sweetsight\sweetsight.log` **only** on exceptions, self-test failures, or Circuit Breaker events (**0 file opens / 0 disk I/O during healthy operation**). Auto-rotates at 256 KB and logs privacy-safe `module+RVA` addresses only (no usernames or full user paths).
- **PDB-Free Windows Update Resilience:** No symbol-server downloads, no hardcoded memory offsets, and no `dbghelp.dll`/`symsrv.dll` bloat. Includes a live startup self-test for `uxtheme.dll` ordinal `74` (`GetThemeClass`), automatic fallback from `SetWindowCompositionAttribute` to official `DWMSBT_TRANSIENTWINDOW`, and an `ntdll!RtlGetVersion` Windows 11 (`Build >= 22000`) gate.

---

## Architecture

```text
sweetsight_loader.exe (CFG-enabled one-shot launcher & native installer -> exits immediately, 0 persistent .exe)
  └─> explorer.exe
        └─> Sweetsight.dll (single native C++20 /guard:cf module)
              ├── TaskbarController  (Windows.UI.Xaml.dll UWP TAP + 165 Hz GPU auto-hide + multi-monitor/DPI isolation)
              ├── ExplorerController (SetWinEventHook + DWM Acrylic + boundary-SEH CFG-safe IAT glass + ordinal 74 self-test)
              ├── ExplorerXamlTap    (Microsoft.Internal.FrameworkUdk.dll WinUI 3 TAP + SEH guard)
              └── diag_log           (error-only 256 KB rotating logger + zero-process HKCU Circuit Breaker)
```

---

## Install (1-Click or From Source)

### Option A: Prebuilt Release (No Visual Studio Needed)
1. Download `Sweetsight-x64.zip` from **GitHub Releases** and extract it.
2. Double-click **`Install_Sweetsight.cmd`** (to remove later, double-click **`Uninstall_Sweetsight.cmd`**).

### Option B: Build & Install From Source
Requires **Visual Studio 2022 / Build Tools** (MSVC C++20 + Windows 11 SDK) and **Windows 11**.

```powershell
# 1. Build CFG-enabled Sweetsight.dll and sweetsight_loader.exe
powershell -ExecutionPolicy Bypass -File .\build.ps1

# 2. Install, activate immediately, and register zero-delay logon startup
powershell -ExecutionPolicy Bypass -File .\install.ps1
```

---

## CLI Flags & Exit Codes (`sweetsight_loader.exe`)

| Flag | Description |
| :--- | :--- |
| *(none)* | Silent attach/apply (respects SafeMode, Left Shift bypass, Win11 gate) |
| `--install` | Reset SafeMode, register zero-delay logon startup, and activate immediately |
| `--uninstall` | Restore defaults, remove tasks, registry keys, and `%LOCALAPPDATA%\Sweetsight` |
| `--reset-safemode` | Clear Circuit Breaker `SafeMode` and per-module fault flags |
| `--status` | Query live state without modifying anything |
| `--refresh` | Re-apply taskbar and File Explorer glass styling |
| `--restore` | Temporarily restore default Windows 11 appearance |
| `--reveal` | Force-reveal hidden taskbar |
| `--dump` | Write live diagnostics to `%LOCALAPPDATA%\Sweetsight\dump.txt` |

**Exit Codes:** `0` Success/Active · `1` Inactive (`--status`) · `2` `explorer.exe` not found · `6` `Sweetsight.dll` missing · `10` Legacy build active · `20` Circuit Breaker SafeMode active · `21` Windows Safe Mode skipped · `22` Left Shift bypass held · `23` Unsupported Windows version (`< 22000`).

---

## License
MIT License — see [LICENSE](LICENSE).
