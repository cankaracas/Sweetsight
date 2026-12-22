// explorer_xaml_tap.cpp — Multi-window WinUI 3 XAML Diagnostics TAP for Windows 11 File Explorer
// Uses pure Windows SDK <xamlom.h> against Microsoft.Internal.FrameworkUdk.dll.
// AdviseVisualTreeChange runs on a one-shot background thread (avoids Advising::RunOnUIThread hang),
// while OnVisualTreeChange and all IVisualTreeService3 property calls run natively on each
// window's owning WinUI 3 UI thread using thread_local brush handles.

#include "explorer_xaml_tap.h"
#include "common.h"
#include "diag_log.h"

#include <xamlom.h>
#include <oleauto.h>
#include <atomic>
#include <cwchar>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using FnInitializeXamlDiagnosticsEx = HRESULT(WINAPI*)(
    LPCWSTR endPointName,
    DWORD pid,
    LPCWSTR wszDllXamlDiagnostics,
    LPCWSTR wszTAPDllName,
    CLSID tapClsid,
    LPCWSTR wszInitializationData);

struct TrackedWinUIElement {
    InstanceHandle parent{0};
    std::wstring type;
    std::wstring name;
};

struct ModifiedWinUIProp {
    DWORD tid{0};
    InstanceHandle handle{0};
    unsigned int propIndex{0};
};

struct StyledDiagEntry {
    DWORD tid{0};
    std::wstring name;
    std::wstring type;
    std::wstring prop;
    HRESULT hr{S_OK};
};

enum class TargetBrushKind {
    None = 0,
    TransparentBg,
    TransparentBgAndBorder,
    CommandBarHairline,
    GlassPillBgAndBorder,
    SelectedTabFill,
};

struct ThreadBrushCache {
    IVisualTreeService3* vts{nullptr};
    InstanceHandle transparent{0};
    InstanceHandle darkTab{0};
    InstanceHandle lightTab{0};
    InstanceHandle darkPillBg{0};
    InstanceHandle lightPillBg{0};
    InstanceHandle darkPillBorder{0};
    InstanceHandle lightPillBorder{0};
    InstanceHandle darkHairline{0};
    InstanceHandle lightHairline{0};

    void EnsureVts(IVisualTreeService3* cur) {
        if (vts != cur) {
            vts = cur;
            transparent = 0;
            darkTab = 0;
            lightTab = 0;
            darkPillBg = 0;
            lightPillBg = 0;
            darkPillBorder = 0;
            lightPillBorder = 0;
            darkHairline = 0;
            lightHairline = 0;
        }
    }
};

thread_local ThreadBrushCache t_brushes;

struct FreePropertyChainGuard {
    unsigned int srcCount{0};
    PropertyChainSource* sources{nullptr};
    unsigned int propCount{0};
    PropertyChainValue* props{nullptr};

    ~FreePropertyChainGuard() {
        if (sources) {
            for (unsigned int i = 0; i < srcCount; ++i) {
                if (sources[i].TargetType) SysFreeString(sources[i].TargetType);
                if (sources[i].Name) SysFreeString(sources[i].Name);
            }
            CoTaskMemFree(sources);
        }
        if (props) {
            for (unsigned int i = 0; i < propCount; ++i) {
                if (props[i].Type) SysFreeString(props[i].Type);
                if (props[i].DeclaringType) SysFreeString(props[i].DeclaringType);
                if (props[i].ValueType) SysFreeString(props[i].ValueType);
                if (props[i].ItemType) SysFreeString(props[i].ItemType);
                if (props[i].Value) SysFreeString(props[i].Value);
                if (props[i].PropertyName) SysFreeString(props[i].PropertyName);
            }
            CoTaskMemFree(props);
        }
    }
};

class WinUI3TreeCallback : public IVisualTreeServiceCallback2 {
public:
    WinUI3TreeCallback() { g_refCount.fetch_add(1, std::memory_order_relaxed); }
    ~WinUI3TreeCallback() { g_refCount.fetch_sub(1, std::memory_order_relaxed); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IVisualTreeServiceCallback) || riid == __uuidof(IVisualTreeServiceCallback2)) {
            *ppv = static_cast<IVisualTreeServiceCallback2*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(m_refs.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = m_refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete this;
        return static_cast<ULONG>(r);
    }

    HRESULT STDMETHODCALLTYPE OnVisualTreeChange(
        ParentChildRelation relation,
        VisualElement element,
        VisualMutationType mutationType) override;

    HRESULT STDMETHODCALLTYPE OnElementStateChanged(
        InstanceHandle /*element*/,
        VisualElementState /*elementState*/,
        LPCWSTR /*context*/) override {
        return S_OK;
    }

private:
    std::atomic<LONG> m_refs{1};
};

class ExplorerXamlTapImpl {
public:
    static ExplorerXamlTapImpl& Instance() {
        static ExplorerXamlTapImpl s_inst;
        return s_inst;
    }

    void InitializeFromSite(IUnknown* pSite) {
        if (!pSite) return;
        if (CircuitBreaker_IsSafeMode() || CircuitBreaker_IsExplorerDisabled()) return;
        IVisualTreeService3* vtsToAdvise = nullptr;
        WinUI3TreeCallback* cbToAdvise = nullptr;

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_attached.load(std::memory_order_relaxed)) return;

            if (FAILED(pSite->QueryInterface(IID_PPV_ARGS(&m_diag))) || !m_diag) {
                return;
            }
            if (FAILED(pSite->QueryInterface(IID_PPV_ARGS(&m_vts))) || !m_vts) {
                return;
            }

            DWORD lightVal = 0;
            DWORD cb = sizeof(lightVal);
            if (RegGetValueW(HKEY_CURRENT_USER,
                             L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                             L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &lightVal, &cb) == ERROR_SUCCESS) {
                m_isLightTheme.store(lightVal != 0, std::memory_order_relaxed);
            }

            if (!m_callback) {
                m_callback = new (std::nothrow) WinUI3TreeCallback();
            }

            m_attached.store(true, std::memory_order_release);
            m_lastAttachHr.store(S_OK, std::memory_order_release);

            vtsToAdvise = m_vts;
            cbToAdvise = m_callback;
            if (vtsToAdvise) vtsToAdvise->AddRef();
            if (cbToAdvise) cbToAdvise->AddRef();
        }

        // One-shot background thread ONLY for AdviseVisualTreeChange so WinUI 3's
        // Advising::RunOnUIThread never deadlocks on SetSite's thread.
        if (vtsToAdvise && cbToAdvise) {
            std::thread([this, vtsToAdvise, cbToAdvise]() {
                CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                HRESULT hr = vtsToAdvise->AdviseVisualTreeChange(cbToAdvise);
                m_lastAdviseHr.store(hr, std::memory_order_release);
                if (FAILED(hr)) {
                    wchar_t buf[96]{};
                    _snwprintf_s(buf, _TRUNCATE, L"AdviseVisualTreeChange failed hr=0x%08lX", static_cast<unsigned long>(hr));
                    LogDiagEvent(L"WARN", L"ExplorerXamlTap", buf);
                }
                cbToAdvise->Release();
                vtsToAdvise->Release();
                CoUninitialize();
            }).detach();
        } else {
            if (cbToAdvise) cbToAdvise->Release();
            if (vtsToAdvise) vtsToAdvise->Release();
        }
    }

    void TryAttachWinUI3TapAsync() {
        if (CircuitBreaker_IsSafeMode() || CircuitBreaker_IsExplorerDisabled()) return;
        if (m_attached.load(std::memory_order_acquire)) return;
        if (m_attaching.exchange(true, std::memory_order_acq_rel)) return;

        std::thread([this]() {
            struct Guard {
                std::atomic<bool>& flag;
                ~Guard() { flag.store(false, std::memory_order_release); }
            } guard{m_attaching};

            if (m_attached.load(std::memory_order_acquire)) return;

            HMODULE hUdk = GetModuleHandleW(L"Microsoft.Internal.FrameworkUdk.dll");
            if (!hUdk) return;

            auto fnInit = reinterpret_cast<FnInitializeXamlDiagnosticsEx>(
                GetProcAddress(hUdk, "InitializeXamlDiagnosticsEx"));
            if (!fnInit) return;

            wchar_t dllPath[MAX_PATH]{};
            if (GetModuleFileNameW(g_module, dllPath, MAX_PATH) == 0) return;

            DWORD pid = GetCurrentProcessId();
            HRESULT hr = E_FAIL;
            for (int i = 1; i <= 128; ++i) {
                if (m_attached.load(std::memory_order_acquire)) {
                    hr = S_OK;
                    break;
                }
                std::wstring ep = L"WinUIVisualDiagConnection" + std::to_wstring(i);
                hr = fnInit(ep.c_str(), pid, L"", dllPath, CLSID_SweetsightExplorerTap, L"");
                if (hr != HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) {
                    break;
                }
            }
            m_lastAttachHr.store(hr, std::memory_order_release);
            if (FAILED(hr)) {
                wchar_t buf[96]{};
                _snwprintf_s(buf, _TRUNCATE, L"InitializeXamlDiagnosticsEx failed hr=0x%08lX", static_cast<unsigned long>(hr));
                LogDiagEvent(L"WARN", L"ExplorerXamlTap", buf);
            }
        }).detach();
    }

    void SetActive(bool active, bool isLightTheme) {
        m_active.store(active, std::memory_order_release);
        m_isLightTheme.store(isLightTheme, std::memory_order_release);
        if (active) {
            if (!m_attached.load(std::memory_order_acquire)) {
                TryAttachWinUI3TapAsync();
            }
        }
    }

    // Invoked natively on EACH File Explorer window's owning WinUI 3 UI thread
    void OnVisualTreeChange(
        ParentChildRelation relation,
        const VisualElement& element,
        VisualMutationType mutationType) {

        if (mutationType == Add) {
            TrackedWinUIElement info{};
            info.parent = relation.Parent;
            if (element.Type) info.type = element.Type;
            if (element.Name) info.name = element.Name;

            TargetBrushKind kind = TargetBrushKind::None;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_elements[element.Handle] = info;
                if (m_active.load(std::memory_order_relaxed)) {
                    TrackedWinUIElement parentInfo{};
                    auto pit = m_elements.find(relation.Parent);
                    if (pit != m_elements.end()) parentInfo = pit->second;
                    kind = ClassifyElement(info, parentInfo);
                }
            }

            // Always unlock m_mutex BEFORE calling IVisualTreeService3 on the UI thread
            if (kind != TargetBrushKind::None) {
                ApplyBrushOnCurrentUiThread(element.Handle, info, kind);
            }
        } else if (mutationType == Remove) {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_elements.erase(element.Handle);
        }
    }

    void ReapplyAll() {
        // Multi-window UI-thread safe: only new visual tree updates apply on their owning thread
    }

    void RestoreAll() {
        DWORD curTid = GetCurrentThreadId();
        IVisualTreeService3* vts = nullptr;
        std::vector<ModifiedWinUIProp> toClear;
        std::vector<ModifiedWinUIProp> remaining;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            vts = m_vts;
            if (vts) vts->AddRef();
            for (const auto& item : m_modifiedProps) {
                if (item.tid == curTid) toClear.push_back(item);
                else remaining.push_back(item);
            }
            m_modifiedProps.swap(remaining);
        }
        if (vts) {
            for (const auto& item : toClear) {
                try {
                    vts->ClearProperty(item.handle, item.propIndex);
                } catch (...) {}
            }
            vts->Release();
        }
    }

    void AppendDump(std::wofstream& out) {
        std::lock_guard<std::mutex> lock(m_mutex);
        out << L"WinUI3TapAttached=" << (m_attached.load() ? 1 : 0)
            << L" LastAttachHr=0x" << std::hex << m_lastAttachHr.load()
            << L" LastAdviseHr=0x" << m_lastAdviseHr.load() << std::dec
            << L" TrackedWinUIElements=" << m_elements.size()
            << L" StyledWinUIProps=" << m_modifiedProps.size() << L"\n";

        for (const auto& e : m_recentStyled) {
            out << L"  Styled[tid=" << e.tid << L"]: " << e.type;
            if (!e.name.empty()) out << L" #" << e.name;
            out << L" prop=" << e.prop << L" hr=0x" << std::hex << e.hr << std::dec << L"\n";
        }
    }

    void DisableOnFault(DWORD excCode, void* excAddr) {
        m_active.store(false, std::memory_order_release);
        CircuitBreaker_SetExplorerDisabled(L"WinUI3Tap_OnVisualTreeChange");
        LogSehException(L"ExplorerXamlTap", L"OnVisualTreeChange", excCode, excAddr);
    }

    bool IsAttached() const { return m_attached.load(std::memory_order_acquire); }

private:
    ExplorerXamlTapImpl() = default;

    static bool Contains(const std::wstring& hay, const wchar_t* needle) {
        return hay.find(needle) != std::wstring::npos;
    }

    static bool EndsWith(const std::wstring& s, const wchar_t* suffix) {
        size_t n = wcslen(suffix);
        return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
    }

    static TargetBrushKind ClassifyElement(const TrackedWinUIElement& el, const TrackedWinUIElement& parent) {
        // Subtle hairline bottom border on command bar separating chrome from folder view
        if (el.name == L"CommandBarControlRootGrid") {
            return TargetBrushKind::CommandBarHairline;
        }

        // Sleek frosted glass capsules for Address Bar & Search Box (matching Image 1)
        if (el.name == L"FileExplorerAddressBarGrid") {
            return TargetBrushKind::GlassPillBgAndBorder;
        }
        if (el.name == L"BorderElement" &&
            (Contains(parent.type, L"TextBox") || parent.name == L"FileExplorerSearchBox")) {
            return TargetBrushKind::GlassPillBgAndBorder;
        }

        // Active tab pill highlight
        if (el.name == L"SelectedBackgroundPath" && Contains(el.type, L"Path")) {
            return TargetBrushKind::SelectedTabFill;
        }

        // Seamless transparent top chrome, Home (Giriş), Gallery (Galeri), Details (Ayrıntılar) roots
        if (el.name == L"PART_LayoutRoot" ||
            el.name == L"RootContainer" ||
            el.name == L"NormalModeGrid" ||
            el.name == L"Root" ||
            el.name == L"TabContainer" ||
            el.name == L"TabContainerGrid" ||
            el.name == L"TabViewRootGrid" ||
            el.name == L"TabListView" ||
            el.name == L"FileExplorerCommandBar" ||
            el.name == L"FileExplorerSecondaryCommandBar" ||
            el.name == L"NavigationBarControlGrid" ||
            el.name == L"NavigationCommands" ||
            el.name == L"HomeViewRootGrid" ||
            el.name == L"ContentGrid" ||
            el.name == L"PaneContentGrid" ||
            el.name == L"GalleryRootGrid" ||
            el.name == L"DetailsViewControlRootGrid" ||
            el.name == L"LeftBottomBorderLine" ||
            el.name == L"RightBottomBorderLine" ||
            el.name == L"BottomBorderLine" ||
            el.name == L"TabSeparator" ||
            Contains(el.type, L"CommandBarControl") ||
            Contains(el.type, L"NavigationBarControl") ||
            Contains(el.type, L"HomeViewControl") ||
            Contains(el.type, L"GalleryViewControl") ||
            Contains(el.type, L"DetailsViewControl")) {
            return TargetBrushKind::TransparentBgAndBorder;
        }

        // Container children inside WinUI 3 chrome / Home / Gallery / Details / TabView
        bool isContainer =
            EndsWith(el.type, L"Grid") ||
            EndsWith(el.type, L"Border") ||
            EndsWith(el.type, L"Panel") ||
            EndsWith(el.type, L"ScrollViewer") ||
            Contains(el.type, L"CommandBar") ||
            el.name == L"ScrollContentPresenter" ||
            el.name == L"LayoutRoot" ||
            el.name == L"RootGrid" ||
            el.name == L"ContentRoot";

        if (isContainer) {
            if (Contains(parent.type, L"CommandBarControl") ||
                Contains(parent.type, L"NavigationBarControl") ||
                Contains(parent.type, L"HomeView") ||
                Contains(parent.type, L"HomePage") ||
                Contains(parent.type, L"GalleryViewControl") ||
                Contains(parent.type, L"DetailsView") ||
                Contains(parent.type, L"FileExplorerExtensions.") ||
                Contains(parent.type, L"TabView") ||
                parent.name == L"HomeViewRootGrid" ||
                parent.name == L"GalleryRootGrid" ||
                parent.name == L"DetailsViewThumbnail" ||
                parent.name == L"NavigationBarControlGrid" ||
                parent.name == L"CommandBarControlRootGrid") {
                return TargetBrushKind::TransparentBgAndBorder;
            }
        }

        return TargetBrushKind::None;
    }

    static InstanceHandle GetOrCreateSolidBrush(IVisualTreeService3* vts, InstanceHandle& slot, const wchar_t* hexArgb) {
        if (!vts) return 0;
        if (slot == 0) {
            BSTR t = SysAllocString(L"Microsoft.UI.Xaml.Media.SolidColorBrush");
            BSTR v = SysAllocString(hexArgb);
            InstanceHandle h = 0;
            if (SUCCEEDED(vts->CreateInstance(t, v, &h))) {
                slot = h;
            }
            SysFreeString(t);
            SysFreeString(v);
        }
        return slot;
    }

    void SetNamedBrushProperty(
        IVisualTreeService3* vts,
        InstanceHandle handle,
        const TrackedWinUIElement& info,
        const FreePropertyChainGuard& chain,
        const wchar_t* propName,
        InstanceHandle brush) {
        if (!brush || !chain.props) return;
        DWORD tid = GetCurrentThreadId();
        for (unsigned int i = 0; i < chain.propCount; ++i) {
            if (!chain.props[i].PropertyName || _wcsicmp(chain.props[i].PropertyName, propName) != 0) continue;
            bool isBrush = (chain.props[i].Type && wcsstr(chain.props[i].Type, L"Brush") != nullptr) ||
                           (chain.props[i].ValueType && wcsstr(chain.props[i].ValueType, L"Brush") != nullptr);
            if (!isBrush) continue;
            unsigned int propIdx = chain.props[i].Index;
            HRESULT hr = E_FAIL;
            try {
                hr = vts->SetProperty(handle, brush, propIdx);
            } catch (...) {
                hr = E_UNEXPECTED;
            }
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (SUCCEEDED(hr)) {
                    m_modifiedProps.push_back(ModifiedWinUIProp{tid, handle, propIdx});
                }
                if (m_recentStyled.size() >= 18) {
                    m_recentStyled.erase(m_recentStyled.begin());
                }
                m_recentStyled.push_back(StyledDiagEntry{tid, info.name, info.type, propName, hr});
            }
            break;
        }
    }

    void ApplyBrushOnCurrentUiThread(InstanceHandle handle, const TrackedWinUIElement& info, TargetBrushKind kind) {
        IVisualTreeService3* vts = nullptr;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            vts = m_vts;
            if (!vts) return;
            vts->AddRef();
        }

        struct VtsGuard {
            IVisualTreeService3* p;
            ~VtsGuard() { if (p) p->Release(); }
        } vtsGuard{vts};

        t_brushes.EnsureVts(vts);

        FreePropertyChainGuard chain{};
        HRESULT hr = vts->GetPropertyValuesChain(
            handle, &chain.srcCount, &chain.sources, &chain.propCount, &chain.props);
        if (FAILED(hr) || !chain.props) return;

        bool light = m_isLightTheme.load(std::memory_order_relaxed);
        InstanceHandle transparent = GetOrCreateSolidBrush(vts, t_brushes.transparent, L"#00000000");

        if (kind == TargetBrushKind::TransparentBg) {
            SetNamedBrushProperty(vts, handle, info, chain, L"Background", transparent);
        } else if (kind == TargetBrushKind::TransparentBgAndBorder) {
            SetNamedBrushProperty(vts, handle, info, chain, L"Background", transparent);
            SetNamedBrushProperty(vts, handle, info, chain, L"BorderBrush", transparent);
        } else if (kind == TargetBrushKind::CommandBarHairline) {
            InstanceHandle hairline = light
                ? GetOrCreateSolidBrush(vts, t_brushes.lightHairline, L"#22000000")
                : GetOrCreateSolidBrush(vts, t_brushes.darkHairline, L"#1EFFFFFF");
            SetNamedBrushProperty(vts, handle, info, chain, L"Background", transparent);
            SetNamedBrushProperty(vts, handle, info, chain, L"BorderBrush", hairline);
        } else if (kind == TargetBrushKind::GlassPillBgAndBorder) {
            InstanceHandle pillBg = light
                ? GetOrCreateSolidBrush(vts, t_brushes.lightPillBg, L"#32FFFFFF")
                : GetOrCreateSolidBrush(vts, t_brushes.darkPillBg, L"#14FFFFFF");
            InstanceHandle pillBorder = light
                ? GetOrCreateSolidBrush(vts, t_brushes.lightPillBorder, L"#28000000")
                : GetOrCreateSolidBrush(vts, t_brushes.darkPillBorder, L"#1CFFFFFF");
            SetNamedBrushProperty(vts, handle, info, chain, L"Background", pillBg);
            SetNamedBrushProperty(vts, handle, info, chain, L"BorderBrush", pillBorder);
        } else if (kind == TargetBrushKind::SelectedTabFill) {
            InstanceHandle tabFill = light
                ? GetOrCreateSolidBrush(vts, t_brushes.lightTab, L"#45FFFFFF")
                : GetOrCreateSolidBrush(vts, t_brushes.darkTab, L"#20FFFFFF");
            SetNamedBrushProperty(vts, handle, info, chain, L"Fill", tabFill);
        }
    }

    std::mutex m_mutex;
    std::atomic<bool> m_attached{false};
    std::atomic<bool> m_attaching{false};
    std::atomic<bool> m_active{true};
    std::atomic<bool> m_isLightTheme{false};
    std::atomic<HRESULT> m_lastAttachHr{E_NOTIMPL};
    std::atomic<HRESULT> m_lastAdviseHr{E_NOTIMPL};

    IXamlDiagnostics* m_diag{nullptr};
    IVisualTreeService3* m_vts{nullptr};
    WinUI3TreeCallback* m_callback{nullptr};

    std::unordered_map<InstanceHandle, TrackedWinUIElement> m_elements;
    std::vector<ModifiedWinUIProp> m_modifiedProps;
    std::vector<StyledDiagEntry> m_recentStyled;
};

static LONG CaptureTapSehInfo(EXCEPTION_POINTERS* ep, DWORD* outCode, void** outAddr) {
    if (ep && ep->ExceptionRecord) {
        *outCode = ep->ExceptionRecord->ExceptionCode;
        *outAddr = ep->ExceptionRecord->ExceptionAddress;
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

static void InvokeVisualTreeChangeSafe(
    ParentChildRelation relation,
    VisualElement element,
    VisualMutationType mutationType) {
    DWORD excCode = 0;
    void* excAddr = nullptr;
    __try {
        ExplorerXamlTapImpl::Instance().OnVisualTreeChange(relation, element, mutationType);
    } __except (CaptureTapSehInfo(GetExceptionInformation(), &excCode, &excAddr)) {
        ExplorerXamlTapImpl::Instance().DisableOnFault(excCode, excAddr);
    }
}

HRESULT STDMETHODCALLTYPE WinUI3TreeCallback::OnVisualTreeChange(
    ParentChildRelation relation,
    VisualElement element,
    VisualMutationType mutationType) {
    InvokeVisualTreeChangeSafe(relation, element, mutationType);
    return S_OK;
}

} // namespace

ExplorerXamlTap& ExplorerXamlTap::Instance() {
    static ExplorerXamlTap s_inst;
    return s_inst;
}

void ExplorerXamlTap::InitializeFromSite(IUnknown* pSite) {
    ExplorerXamlTapImpl::Instance().InitializeFromSite(pSite);
}

void ExplorerXamlTap::TryAttachWinUI3TapAsync() {
    ExplorerXamlTapImpl::Instance().TryAttachWinUI3TapAsync();
}

void ExplorerXamlTap::SetActive(bool active, bool isLightTheme) {
    ExplorerXamlTapImpl::Instance().SetActive(active, isLightTheme);
}

void ExplorerXamlTap::ReapplyAll() {
    ExplorerXamlTapImpl::Instance().ReapplyAll();
}

void ExplorerXamlTap::RestoreAll() {
    ExplorerXamlTapImpl::Instance().RestoreAll();
}

void ExplorerXamlTap::AppendDump(std::wofstream& out) {
    ExplorerXamlTapImpl::Instance().AppendDump(out);
}

bool ExplorerXamlTap::IsAttached() const {
    return ExplorerXamlTapImpl::Instance().IsAttached();
}
