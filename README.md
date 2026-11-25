# Sweetsight

An ultra-lightweight, 100% native C++20 / WinRT **Liquid Glass** enhancement for **Windows 11** (`24H2` / `26H2`), bringing full frosted-glass translucency to both the **Taskbar** and **File Explorer** directly inside `explorer.exe` — with **zero background `.exe` processes** and **zero third-party tools** (no Windhawk, TranslucentTB, or ExplorerBlurMica binaries).

---

## Features

### 1. Liquid Glass Taskbar
- **True Click-Through Transparency:** Collapses the stock opaque taskbar backdrop and applies a dynamic `SetWindowRgn` mask around the icon dock and system tray pills so empty space passes clicks straight through to windows underneath.
- **Frosted Glass Pills:** Wraps the centered app dock and system tray in soft, rounded frosted-glass pills.
- **Native 165 Hz GPU Auto-Hide:** Uses Windows Composition (`ElementCompositionPreview` + `Vector3KeyFrameAnimation`) for fluid, monitor-refresh-rate reveal/hide animations, paired with a dedicated `THREAD_PRIORITY_ABOVE_NORMAL` `WH_MOUSE_LL` edge-hover detector.
- **Zero-Delay Startup:** Uses Task Scheduler (`AtLogOn PT0S`, Priority 4 + `Winlogon` Event 1002) and `Explorer\Serialize` zero-delay tuning so Sweetsight attaches the instant `explorer.exe` creates the shell.

### 2. Liquid Glass File Explorer (`CabinetWClass`)
- **Deep Frosted-Glass Acrylic (`AccentBlurBehind`):** Pairs `DwmExtendFrameIntoClientArea(-1)` and `DWMWA_SYSTEMBACKDROP_TYPE = DWMSBT_NONE` with `DwmEnableBlurBehindWindow` + `SetWindowCompositionAttribute(ACCENT_ENABLE_ACRYLICBLURBEHIND)` (`#5816100C` dark / `#55FAF5F2` light), eliminating Windows 11's milky grey System Acrylic wash so wallpapers and behind-window pages glow vibrantly through silky frosted glass.
- **WinUI 3 XAML TAP Integration:** Attaches an in-process `<xamlom.h>` Diagnostics TAP (`Microsoft.Internal.FrameworkUdk.dll`) across both single-process and separate-process File Explorer instances to clear opaque WinUI 3 chrome across the tab bar, address bar, command bar, Home, Gallery, and Details pane while styling frosted glass capsules around the active tab, address bar, and search box.
- **CFG/XFG-Safe DirectUI & TreeView Glass:** Uses a minimal, `/guard:cf`-compiled PE IAT patcher (zero inline machine-code patching) scoped strictly to File Explorer Win32/DirectUI DLLs, turning opaque folder/navigation backgrounds translucent while preserving crisp ClearType text alpha via `BeginBufferedPaint`.
- **Event-Driven ~0% Idle Overhead:** Tracks `CabinetWClass` windows with `SetWinEventHook` — measured **`0.008%` idle CPU** across `explorer.exe` (20 logical cores) with **0 persistent `.exe` processes** (`Sweetsight.dll` 486 KB + `sweetsight_loader.exe` 123 KB).

---

## Architecture

```text
sweetsight_loader.exe (one-shot injector -> exits in ~150 ms, 0 persistent .exe)
  └─> explorer.exe
        └─> Sweetsight.dll (single native C++20 /guard:cf module)
              ├── TaskbarController  (Windows.UI.Xaml.dll UWP TAP + 165 Hz GPU auto-hide)
              ├── ExplorerController (SetWinEventHook + DWM Acrylic + CFG-safe IAT glass)
              └── ExplorerXamlTap    (Microsoft.Internal.FrameworkUdk.dll WinUI 3 TAP)
```

---

## Build & Install

Requires **Visual Studio 2022 / Build Tools** (MSVC C++20 + Windows 11 SDK) and **Windows 11**.

```powershell
# 1. Build Sweetsight.dll and sweetsight_loader.exe
powershell -ExecutionPolicy Bypass -File .\build.ps1

# 2. Install, activate immediately, and register zero-delay logon startup
powershell -ExecutionPolicy Bypass -File .\install.ps1
```

### Maintenance & Removal
- **Reload / Refresh:** `powershell -ExecutionPolicy Bypass -File .\reload.ps1`
- **Restore Default Windows 11 & Uninstall:** `powershell -ExecutionPolicy Bypass -File .\uninstall.ps1`
- **Diagnostics:** `.\bin\sweetsight_loader.exe --dump` writes live state to `%LOCALAPPDATA%\Sweetsight\dump.txt`.

---

## License
MIT License — see [LICENSE](LICENSE).
