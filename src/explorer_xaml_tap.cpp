// explorer_xaml_tap.cpp — WinUI 3 XAML Diagnostics TAP for Windows 11 File Explorer
// Uses pure Windows SDK <xamlom.h> against Microsoft.Internal.FrameworkUdk.dll.
// AdviseVisualTreeChange runs on a one-shot background thread (avoids Advising::RunOnUIThread hang),
// while OnVisualTreeChange and all IVisualTreeService3 property calls run on the WinUI 3 UI thread.

#include "explorer_xaml_tap.h"
#include "common.h"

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
    InstanceHandle handle{0};
    unsigned int propIndex{0};
};

enum class TargetBrushKind {
    None = 0,
    TransparentBg,
    TransparentBgAndBorder,
    GlassPillBgAndBorder,
    SelectedTabFill,
};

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
        }).detach();
    }

    void SetActive(bool active, bool isLightTheme) {
        m_active.store(active, std::memory_order_release);
        m_isLightTheme.store(isLightTheme, std::memory_order_release);
        if (active) {
            if (!m_attached.load(std::memory_order_acquire)) {
                TryAttachWinUI3TapAsync();
            } else if (GetCurrentThreadId() == m_xamlThreadId.load(std::memory_order_acquire)) {
                ReapplyAll();
            }
        } else {
            if (GetCurrentThreadId() == m_xamlThreadId.load(std::memory_order_acquire)) {
                RestoreAll();
            }
        }
    }

    // Invoked natively on the WinUI 3 UI thread
    void OnVisualTreeChange(
        ParentChildRelation relation,
        const VisualElement& element,
        VisualMutationType mutationType) {

        DWORD tid = GetCurrentThreadId();
        if (m_xamlThreadId.load(std::memory_order_relaxed) == 0) {
            m_xamlThreadId.store(tid, std::memory_order_release);
        }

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
                ApplyBrushOnUiThread(element.Handle, kind);
            }
        } else if (mutationType == Remove) {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_elements.erase(element.Handle);
        }
    }

    void ReapplyAll() {
        if (!m_attached.load(std::memory_order_acquire)) return;
        if (GetCurrentThreadId() != m_xamlThreadId.load(std::memory_order_acquire)) return;

        std::vector<std::pair<InstanceHandle, TargetBrushKind>> targets;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (const auto& kv : m_elements) {
                TrackedWinUIElement parentInfo{};
                auto pit = m_elements.find(kv.second.parent);
                if (pit != m_elements.end()) parentInfo = pit->second;
                TargetBrushKind kind = ClassifyElement(kv.second, parentInfo);
                if (kind != TargetBrushKind::None) {
                    targets.emplace_back(kv.first, kind);
                }
            }
        }
        for (const auto& t : targets) {
            ApplyBrushOnUiThread(t.first, t.second);
        }
    }

    void RestoreAll() {
        if (GetCurrentThreadId() != m_xamlThreadId.load(std::memory_order_acquire)) return;
        IVisualTreeService3* vts = nullptr;
        std::vector<ModifiedWinUIProp> toClear;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            vts = m_vts;
            if (vts) vts->AddRef();
            toClear.swap(m_modifiedProps);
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

        int listed = 0;
        for (const auto& kv : m_elements) {
            const auto& el = kv.second;
            if (!el.name.empty() ||
                el.type.find(L"CommandBar") != std::wstring::npos ||
                el.type.find(L"NavigationBar") != std::wstring::npos ||
                el.type.find(L"TabView") != std::wstring::npos ||
                el.type.find(L"Gallery") != std::wstring::npos) {
                out << L"  WinUIEl: " << el.type;
                if (!el.name.empty()) out << L" #" << el.name;
                out << L"\n";
                if (++listed >= 45) break;
            }
        }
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
        // Seamless transparent top chrome & content roots (single continuous sheet of glass)
        if (el.name == L"PART_LayoutRoot" ||
            el.name == L"RootContainer" ||
            el.name == L"TabContainer" ||
            el.name == L"TabContainerGrid" ||
            el.name == L"TabViewRootGrid" ||
            el.name == L"TabListView" ||
            el.name == L"CommandBarControlRootGrid" ||
            el.name == L"FileExplorerCommandBar" ||
            el.name == L"FileExplorerSecondaryCommandBar" ||
            el.name == L"NavigationBarControlGrid" ||
            el.name == L"NavigationCommands" ||
            el.name == L"HomeViewRootGrid" ||
            el.name == L"GalleryRootGrid" ||
            el.name == L"DetailsViewControlRootGrid" ||
            el.name == L"LeftBottomBorderLine" ||
            el.name == L"RightBottomBorderLine" ||
            el.name == L"BottomBorderLine") {
            return TargetBrushKind::TransparentBgAndBorder;
        }

        // Sleek frosted glass capsules for Address Bar & Search Box (matching Liquid Glass reference)
        if (el.name == L"FileExplorerAddressBarGrid") {
            return TargetBrushKind::GlassPillBgAndBorder;
        }
        if (el.name == L"BorderElement" &&
            (Contains(parent.type, L"TextBox") || parent.name == L"FileExplorerSearchBox")) {
            return TargetBrushKind::GlassPillBgAndBorder;
        }

        if (el.name == L"SelectedBackgroundPath" && Contains(el.type, L"Path")) {
            return TargetBrushKind::SelectedTabFill;
        }

        if (EndsWith(el.type, L"Grid") || EndsWith(el.type, L"Border") || Contains(el.type, L"CommandBar")) {
            if (Contains(parent.type, L"CommandBarControl") ||
                Contains(parent.type, L"NavigationBarControl") ||
                Contains(parent.type, L"GalleryViewControl") ||
                Contains(parent.type, L"FileExplorerExtensions.") ||
                Contains(parent.type, L"TabView") ||
                parent.name == L"DetailsViewThumbnail") {
                return TargetBrushKind::TransparentBg;
            }
        }

        if ((el.name == L"LayoutRoot" || el.name == L"RootGrid" || el.name == L"ContentRoot") &&
            (Contains(parent.type, L"TabView") || Contains(parent.type, L"FileExplorerExtensions."))) {
            return TargetBrushKind::TransparentBg;
        }

        return TargetBrushKind::None;
    }

    InstanceHandle GetOrCreateSolidBrush(IVisualTreeService3* vts, InstanceHandle& slot, const wchar_t* hexArgb) {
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
        const FreePropertyChainGuard& chain,
        const wchar_t* propName,
        InstanceHandle brush) {
        if (!brush || !chain.props) return;
        for (unsigned int i = 0; i < chain.propCount; ++i) {
            if (!chain.props[i].PropertyName || _wcsicmp(chain.props[i].PropertyName, propName) != 0) continue;
            bool isBrush = (chain.props[i].Type && wcsstr(chain.props[i].Type, L"Brush") != nullptr) ||
                           (chain.props[i].ValueType && wcsstr(chain.props[i].ValueType, L"Brush") != nullptr);
            if (!isBrush) continue;
            unsigned int propIdx = chain.props[i].Index;
            try {
                if (SUCCEEDED(vts->SetProperty(handle, brush, propIdx))) {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_modifiedProps.push_back(ModifiedWinUIProp{handle, propIdx});
                }
            } catch (...) {}
            break;
        }
    }

    void ApplyBrushOnUiThread(InstanceHandle handle, TargetBrushKind kind) {
        if (GetCurrentThreadId() != m_xamlThreadId.load(std::memory_order_acquire)) return;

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

        FreePropertyChainGuard chain{};
        HRESULT hr = vts->GetPropertyValuesChain(
            handle, &chain.srcCount, &chain.sources, &chain.propCount, &chain.props);
        if (FAILED(hr) || !chain.props) return;

        bool light = m_isLightTheme.load(std::memory_order_relaxed);
        InstanceHandle transparent = GetOrCreateSolidBrush(vts, m_transparentBrush, L"#00000000");

        if (kind == TargetBrushKind::TransparentBg) {
            SetNamedBrushProperty(vts, handle, chain, L"Background", transparent);
        } else if (kind == TargetBrushKind::TransparentBgAndBorder) {
            SetNamedBrushProperty(vts, handle, chain, L"Background", transparent);
            SetNamedBrushProperty(vts, handle, chain, L"BorderBrush", transparent);
        } else if (kind == TargetBrushKind::GlassPillBgAndBorder) {
            InstanceHandle pillBg = light
                ? GetOrCreateSolidBrush(vts, m_lightPillBgBrush, L"#38FFFFFF")
                : GetOrCreateSolidBrush(vts, m_darkPillBgBrush, L"#1CFFFFFF");
            InstanceHandle pillBorder = light
                ? GetOrCreateSolidBrush(vts, m_lightPillBorderBrush, L"#35000000")
                : GetOrCreateSolidBrush(vts, m_darkPillBorderBrush, L"#2AFFFFFF");
            SetNamedBrushProperty(vts, handle, chain, L"Background", pillBg);
            SetNamedBrushProperty(vts, handle, chain, L"BorderBrush", pillBorder);
        } else if (kind == TargetBrushKind::SelectedTabFill) {
            InstanceHandle tabFill = light
                ? GetOrCreateSolidBrush(vts, m_lightTabBrush, L"#45FFFFFF")
                : GetOrCreateSolidBrush(vts, m_darkTabBrush, L"#26FFFFFF");
            SetNamedBrushProperty(vts, handle, chain, L"Fill", tabFill);
        }
    }

    std::mutex m_mutex;
    std::atomic<bool> m_attached{false};
    std::atomic<bool> m_attaching{false};
    std::atomic<bool> m_active{true};
    std::atomic<bool> m_isLightTheme{false};
    std::atomic<DWORD> m_xamlThreadId{0};
    std::atomic<HRESULT> m_lastAttachHr{E_NOTIMPL};
    std::atomic<HRESULT> m_lastAdviseHr{E_NOTIMPL};

    IXamlDiagnostics* m_diag{nullptr};
    IVisualTreeService3* m_vts{nullptr};
    WinUI3TreeCallback* m_callback{nullptr};

    InstanceHandle m_transparentBrush{0};
    InstanceHandle m_darkTabBrush{0};
    InstanceHandle m_lightTabBrush{0};
    InstanceHandle m_darkPillBgBrush{0};
    InstanceHandle m_lightPillBgBrush{0};
    InstanceHandle m_darkPillBorderBrush{0};
    InstanceHandle m_lightPillBorderBrush{0};

    std::unordered_map<InstanceHandle, TrackedWinUIElement> m_elements;
    std::vector<ModifiedWinUIProp> m_modifiedProps;
};

HRESULT STDMETHODCALLTYPE WinUI3TreeCallback::OnVisualTreeChange(
    ParentChildRelation relation,
    VisualElement element,
    VisualMutationType mutationType) {
    ExplorerXamlTapImpl::Instance().OnVisualTreeChange(relation, element, mutationType);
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
