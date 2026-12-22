// explorer_xaml_tap.cpp — Multi-session, multi-endpoint WinUI 3 XAML Diagnostics TAP for File Explorer
// Pure Windows SDK <xamlom.h> against Microsoft.Internal.FrameworkUdk.dll.
// - Scans ALL live WinUIVisualDiagConnection1..128 endpoints (never stops at endpoint 1).
// - Filters sessions strictly to File Explorer (CabinetWClass) UI threads so non-Explorer Shell
//   islands in explorer.exe are never mutated.
// - Deduplicates sessions by COM IUnknown identity and cleans up on SetSite(nullptr) / destroy
//   so Windows can reuse endpoint indices across closed/reopened windows.
// - Runs AdviseVisualTreeChange on a one-shot MTA background thread (avoids Advising::RunOnUIThread hang),
//   while OnVisualTreeChange and all IVisualTreeService3 property calls execute natively on each
//   window's owning WinUI 3 UI thread using thread_local brush handles.

#include "explorer_xaml_tap.h"
#include "common.h"
#include "diag_log.h"

#include <xamlom.h>
#include <oleauto.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cwchar>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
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
    uint64_t sessionId{0};
    DWORD tid{0};
    InstanceHandle handle{0};
    unsigned int propIndex{0};
};

struct StyledDiagEntry {
    uint64_t sessionId{0};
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

bool IsCabinetClassHwnd(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    wchar_t cls[32]{};
    return GetClassNameW(hwnd, cls, 32) > 0 && _wcsicmp(cls, L"CabinetWClass") == 0;
}

bool IsCabinetUiThread(DWORD tid) {
    if (!tid) return false;
    struct Ctx {
        bool found{false};
    } ctx;

    EnumThreadWindows(tid, [](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        if (IsCabinetClassHwnd(hwnd)) {
            c->found = true;
            return FALSE;
        }
        HWND root = GetAncestor(hwnd, GA_ROOT);
        if (root && root != hwnd && IsCabinetClassHwnd(root)) {
            c->found = true;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));

    return ctx.found;
}

struct TapSession;
class WinUI3TreeCallback;

struct TapSession {
    uint64_t id{0};
    int endpointIndex{0};
    void* vtsIdentity{nullptr};
    IXamlDiagnostics* diag{nullptr};
    IVisualTreeService3* vts{nullptr};
    WinUI3TreeCallback* callback{nullptr};
    std::atomic<bool> alive{true};
    std::atomic<int> isCabinetSession{0}; // 0=unknown, 1=CabinetWClass thread, -1=non-Cabinet shell thread
    std::atomic<int> nonCabChecks{0};
    std::atomic<DWORD> ownerTid{0};
    std::atomic<HRESULT> adviseHr{E_NOTIMPL};
    std::atomic<size_t> styledCount{0};
    std::unordered_map<InstanceHandle, TrackedWinUIElement> elements;
};

class WinUI3TreeCallback : public IVisualTreeServiceCallback2 {
public:
    explicit WinUI3TreeCallback(std::weak_ptr<TapSession> session) : m_session(std::move(session)) {
        g_refCount.fetch_add(1, std::memory_order_relaxed);
    }
    ~WinUI3TreeCallback() {
        g_refCount.fetch_sub(1, std::memory_order_relaxed);
    }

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

    std::shared_ptr<TapSession> LockSession() const { return m_session.lock(); }

private:
    std::weak_ptr<TapSession> m_session;
    std::atomic<LONG> m_refs{1};
};

class ExplorerXamlTapImpl {
public:
    static ExplorerXamlTapImpl& Instance() {
        static ExplorerXamlTapImpl s_inst;
        return s_inst;
    }

    uint64_t InitializeFromSite(IUnknown* pSite) {
        if (!pSite) return 0;
        if (CircuitBreaker_IsSafeMode() || CircuitBreaker_IsExplorerDisabled()) return 0;

        IXamlDiagnostics* diag = nullptr;
        IVisualTreeService3* vts = nullptr;
        if (FAILED(pSite->QueryInterface(IID_PPV_ARGS(&diag))) || !diag) {
            return 0;
        }
        if (FAILED(pSite->QueryInterface(IID_PPV_ARGS(&vts))) || !vts) {
            diag->Release();
            return 0;
        }

        IUnknown* vtsUnk = nullptr;
        void* vtsIdentity = vts;
        if (SUCCEEDED(vts->QueryInterface(IID_IUnknown, reinterpret_cast<void**>(&vtsUnk))) && vtsUnk) {
            vtsIdentity = vtsUnk;
            vtsUnk->Release();
        }

        std::shared_ptr<TapSession> session;
        IVisualTreeService3* vtsToAdvise = nullptr;
        WinUI3TreeCallback* cbToAdvise = nullptr;
        int epIndex = m_probingEndpointIndex.load(std::memory_order_acquire);

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_liveVtsIdentities.find(vtsIdentity) != m_liveVtsIdentities.end()) {
                if (epIndex > 0) m_liveEndpoints.insert(epIndex);
                vts->Release();
                diag->Release();
                return 0;
            }

            DWORD lightVal = 0;
            DWORD cb = sizeof(lightVal);
            if (RegGetValueW(HKEY_CURRENT_USER,
                             L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                             L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &lightVal, &cb) == ERROR_SUCCESS) {
                m_isLightTheme.store(lightVal != 0, std::memory_order_relaxed);
            }

            session = std::make_shared<TapSession>();
            session->id = ++m_nextSessionId;
            session->endpointIndex = epIndex;
            session->vtsIdentity = vtsIdentity;
            session->diag = diag;
            session->vts = vts;
            session->callback = new (std::nothrow) WinUI3TreeCallback(session);

            m_sessions[session->id] = session;
            m_liveVtsIdentities.insert(vtsIdentity);
            if (epIndex > 0) {
                m_liveEndpoints.insert(epIndex);
            }
            m_lastAttachHr.store(S_OK, std::memory_order_release);

            vtsToAdvise = session->vts;
            cbToAdvise = session->callback;
            if (vtsToAdvise) vtsToAdvise->AddRef();
            if (cbToAdvise) cbToAdvise->AddRef();
        }

        // One-shot MTA background thread ONLY for AdviseVisualTreeChange so WinUI 3's
        // Advising::RunOnUIThread never deadlocks on SetSite's thread.
        if (vtsToAdvise && cbToAdvise) {
            std::thread([this, session, vtsToAdvise, cbToAdvise]() {
                CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                HRESULT hr = E_FAIL;
                if (session->alive.load(std::memory_order_acquire)) {
                    hr = vtsToAdvise->AdviseVisualTreeChange(cbToAdvise);
                    session->adviseHr.store(hr, std::memory_order_release);
                    m_lastAdviseHr.store(hr, std::memory_order_release);
                    if (FAILED(hr)) {
                        wchar_t buf[128]{};
                        _snwprintf_s(buf, _TRUNCATE, L"AdviseVisualTreeChange failed ep=%d hr=0x%08lX",
                                     session->endpointIndex, static_cast<unsigned long>(hr));
                        LogDiagEvent(L"WARN", L"ExplorerXamlTap", buf);
                    }
                }
                cbToAdvise->Release();
                vtsToAdvise->Release();
                CoUninitialize();
            }).detach();
        } else {
            if (cbToAdvise) cbToAdvise->Release();
            if (vtsToAdvise) vtsToAdvise->Release();
        }

        return session ? session->id : 0;
    }

    void DetachSession(uint64_t sessionId) {
        if (sessionId == 0) return;

        IXamlDiagnostics* diag = nullptr;
        IVisualTreeService3* vts = nullptr;
        WinUI3TreeCallback* cb = nullptr;
        std::shared_ptr<TapSession> session;

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_sessions.find(sessionId);
            if (it == m_sessions.end()) return;
            session = it->second;
            m_sessions.erase(it);

            session->alive.store(false, std::memory_order_release);
            m_liveVtsIdentities.erase(session->vtsIdentity);
            if (session->endpointIndex > 0) {
                m_liveEndpoints.erase(session->endpointIndex);
            }
            session->elements.clear();

            diag = session->diag;
            vts = session->vts;
            cb = session->callback;
            session->diag = nullptr;
            session->vts = nullptr;
            session->callback = nullptr;

            m_modifiedProps.erase(
                std::remove_if(m_modifiedProps.begin(), m_modifiedProps.end(),
                               [sessionId](const ModifiedWinUIProp& p) { return p.sessionId == sessionId; }),
                m_modifiedProps.end());
        }

        if (cb) cb->Release();
        if (vts) vts->Release();
        if (diag) diag->Release();
    }

    void PruneDeadSessions() {
        std::vector<uint64_t> deadIds;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (const auto& kv : m_sessions) {
                DWORD tid = kv.second->ownerTid.load(std::memory_order_relaxed);
                if (tid == 0) continue;
                HANDLE hThread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
                if (!hThread) {
                    deadIds.push_back(kv.first);
                    continue;
                }
                DWORD exitCode = 0;
                bool dead = (GetExitCodeThread(hThread, &exitCode) && exitCode != STILL_ACTIVE);
                CloseHandle(hThread);
                if (dead) {
                    deadIds.push_back(kv.first);
                }
            }
        }
        for (uint64_t id : deadIds) {
            DetachSession(id);
        }
    }

    void TryAttachWinUI3TapAsync() {
        if (CircuitBreaker_IsSafeMode() || CircuitBreaker_IsExplorerDisabled()) return;
        m_scanRequested.store(true, std::memory_order_release);
        if (m_scanning.exchange(true, std::memory_order_acq_rel)) return;

        std::thread([this]() {
            struct ScanGuard {
                std::atomic<bool>& flag;
                ~ScanGuard() { flag.store(false, std::memory_order_release); }
            } guard{m_scanning};

            while (m_scanRequested.exchange(false, std::memory_order_acq_rel)) {
                if (CircuitBreaker_IsSafeMode() || CircuitBreaker_IsExplorerDisabled()) return;

                PruneDeadSessions();

                HMODULE hUdk = GetModuleHandleW(L"Microsoft.Internal.FrameworkUdk.dll");
                if (!hUdk) return;

                auto fnInit = reinterpret_cast<FnInitializeXamlDiagnosticsEx>(
                    GetProcAddress(hUdk, "InitializeXamlDiagnosticsEx"));
                if (!fnInit) return;

                wchar_t dllPath[MAX_PATH]{};
                if (GetModuleFileNameW(g_module, dllPath, MAX_PATH) == 0) return;

                DWORD pid = GetCurrentProcessId();
                for (int i = 1; i <= 128; ++i) {
                    if (CircuitBreaker_IsSafeMode() || CircuitBreaker_IsExplorerDisabled()) return;

                    bool alreadyAttached = false;
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        alreadyAttached = (m_liveEndpoints.find(i) != m_liveEndpoints.end());
                    }
                    if (alreadyAttached) continue;

                    std::wstring ep = L"WinUIVisualDiagConnection" + std::to_wstring(i);
                    m_probingEndpointIndex.store(i, std::memory_order_release);
                    HRESULT hr = fnInit(ep.c_str(), pid, L"", dllPath, CLSID_SweetsightExplorerTap, L"");
                    m_probingEndpointIndex.store(0, std::memory_order_release);

                    if (hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) {
                        continue;
                    }
                    m_lastAttachHr.store(hr, std::memory_order_release);
                    if (SUCCEEDED(hr)) {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        m_liveEndpoints.insert(i);
                    } else if (hr != E_ACCESSDENIED && hr != HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS)) {
                        wchar_t buf[128]{};
                        _snwprintf_s(buf, _TRUNCATE, L"InitializeXamlDiagnosticsEx ep=%d hr=0x%08lX",
                                     i, static_cast<unsigned long>(hr));
                        LogDiagEvent(L"WARN", L"ExplorerXamlTap", buf);
                    }
                    // Continue scanning all remaining endpoints — never stop at the first island!
                }
            }
        }).detach();
    }

    void SetActive(bool active, bool isLightTheme) {
        m_active.store(active, std::memory_order_release);
        m_isLightTheme.store(isLightTheme, std::memory_order_release);
        if (active) {
            TryAttachWinUI3TapAsync();
        }
    }

    void ReapplyAll() {
        if (m_active.load(std::memory_order_acquire)) {
            TryAttachWinUI3TapAsync();
        }
    }

    // Invoked natively on EACH owning WinUI 3 UI thread
    void OnVisualTreeChange(
        const std::shared_ptr<TapSession>& session,
        ParentChildRelation relation,
        const VisualElement& element,
        VisualMutationType mutationType) {

        if (!session || !session->alive.load(std::memory_order_acquire)) return;

        DWORD curTid = GetCurrentThreadId();
        DWORD prevTid = session->ownerTid.load(std::memory_order_relaxed);
        if (prevTid == 0) {
            session->ownerTid.store(curTid, std::memory_order_relaxed);
        }

        // Strict CabinetWClass thread filter: skip non-File-Explorer Shell islands in explorer.exe
        int cabFlag = session->isCabinetSession.load(std::memory_order_relaxed);
        if (cabFlag != 1) {
            if (IsCabinetUiThread(curTid)) {
                session->isCabinetSession.store(1, std::memory_order_relaxed);
                cabFlag = 1;
            } else {
                // Re-check a few times in case CabinetWClass is still being created; then mark -1
                if (cabFlag == 0) {
                    int checks = session->nonCabChecks.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (checks >= 16) {
                        session->isCabinetSession.store(-1, std::memory_order_relaxed);
                    }
                }
                return;
            }
        }

        if (mutationType == Add) {
            TrackedWinUIElement info{};
            info.parent = relation.Parent;
            if (element.Type) info.type = element.Type;
            if (element.Name) info.name = element.Name;

            TargetBrushKind kind = TargetBrushKind::None;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (!session->alive.load(std::memory_order_relaxed)) return;
                session->elements[element.Handle] = info;
                if (m_active.load(std::memory_order_relaxed)) {
                    kind = ClassifyElementWithAncestors(*session, info);
                }
            }

            // Always unlock m_mutex BEFORE calling IVisualTreeService3 on the UI thread
            if (kind != TargetBrushKind::None) {
                ApplyBrushOnCurrentUiThread(session, element.Handle, info, kind);
            }
        } else if (mutationType == Remove) {
            std::lock_guard<std::mutex> lock(m_mutex);
            session->elements.erase(element.Handle);
        }
    }

    void RestoreAll() {
        DWORD curTid = GetCurrentThreadId();
        std::vector<std::pair<IVisualTreeService3*, std::vector<ModifiedWinUIProp>>> work;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            std::unordered_map<uint64_t, std::vector<ModifiedWinUIProp>> grouped;
            std::vector<ModifiedWinUIProp> remaining;
            for (const auto& item : m_modifiedProps) {
                if (item.tid == curTid) grouped[item.sessionId].push_back(item);
                else remaining.push_back(item);
            }
            m_modifiedProps.swap(remaining);

            for (auto& kv : grouped) {
                auto sit = m_sessions.find(kv.first);
                if (sit != m_sessions.end() && sit->second->vts) {
                    sit->second->vts->AddRef();
                    work.emplace_back(sit->second->vts, std::move(kv.second));
                }
            }
        }
        for (auto& entry : work) {
            IVisualTreeService3* vts = entry.first;
            for (const auto& item : entry.second) {
                try {
                    vts->ClearProperty(item.handle, item.propIndex);
                } catch (...) {}
            }
            vts->Release();
        }
    }

    void AppendDump(std::wofstream& out) {
        std::lock_guard<std::mutex> lock(m_mutex);
        size_t cabCount = 0;
        size_t nonCabCount = 0;
        size_t totalElems = 0;
        for (const auto& kv : m_sessions) {
            int f = kv.second->isCabinetSession.load(std::memory_order_relaxed);
            if (f == 1) cabCount++;
            else if (f == -1) nonCabCount++;
            totalElems += kv.second->elements.size();
        }

        out << L"WinUI3Sessions=" << m_sessions.size()
            << L" CabinetSessions=" << cabCount
            << L" NonCabinetSessions=" << nonCabCount
            << L" ActiveEndpoints=[";
        bool firstEp = true;
        std::vector<int> eps(m_liveEndpoints.begin(), m_liveEndpoints.end());
        std::sort(eps.begin(), eps.end());
        for (int ep : eps) {
            if (!firstEp) out << L",";
            out << ep;
            firstEp = false;
        }
        out << L"]"
            << L" LastAttachHr=0x" << std::hex << m_lastAttachHr.load()
            << L" LastAdviseHr=0x" << m_lastAdviseHr.load() << std::dec
            << L" TotalWinUIElements=" << totalElems
            << L" StyledWinUIProps=" << m_modifiedProps.size() << L"\n";

        for (const auto& kv : m_sessions) {
            const auto& s = kv.second;
            out << L"  Session id=" << s->id
                << L" ep=" << s->endpointIndex
                << L" tid=" << s->ownerTid.load(std::memory_order_relaxed)
                << L" cab=" << s->isCabinetSession.load(std::memory_order_relaxed)
                << L" elems=" << s->elements.size()
                << L" styled=" << s->styledCount.load(std::memory_order_relaxed)
                << L" adviseHr=0x" << std::hex << s->adviseHr.load(std::memory_order_relaxed) << std::dec << L"\n";
        }

        for (const auto& e : m_recentStyled) {
            out << L"  Styled[s=" << e.sessionId << L" tid=" << e.tid << L"]: " << e.type;
            if (!e.name.empty()) out << L" #" << e.name;
            out << L" prop=" << e.prop << L" hr=0x" << std::hex << e.hr << std::dec << L"\n";
        }
    }

    void DisableOnFault(DWORD excCode, void* excAddr) {
        m_active.store(false, std::memory_order_release);
        CircuitBreaker_SetExplorerDisabled(L"WinUI3Tap_OnVisualTreeChange");
        LogSehException(L"ExplorerXamlTap", L"OnVisualTreeChange", excCode, excAddr);
    }

    bool IsAttached() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return !m_sessions.empty();
    }

private:
    ExplorerXamlTapImpl() = default;

    static bool Contains(const std::wstring& hay, const wchar_t* needle) {
        return hay.find(needle) != std::wstring::npos;
    }

    static bool EndsWith(const std::wstring& s, const wchar_t* suffix) {
        size_t n = wcslen(suffix);
        return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
    }

    static bool IsProtectedInteractiveControl(const TrackedWinUIElement& el) {
        return EndsWith(el.type, L".Button") ||
               EndsWith(el.type, L".ToggleButton") ||
               EndsWith(el.type, L".AppBarButton") ||
               EndsWith(el.type, L".AppBarToggleButton") ||
               EndsWith(el.type, L".SplitButton") ||
               EndsWith(el.type, L".DropDownButton") ||
               EndsWith(el.type, L".CheckBox") ||
               EndsWith(el.type, L".RadioButton") ||
               EndsWith(el.type, L".ComboBox") ||
               EndsWith(el.type, L".ListViewItem") ||
               EndsWith(el.type, L".GridViewItem") ||
               EndsWith(el.type, L".MenuFlyoutPresenter") ||
               EndsWith(el.type, L".MenuFlyoutItem") ||
               EndsWith(el.type, L".ToolTip") ||
               EndsWith(el.type, L".Popup") ||
               EndsWith(el.type, L".FlyoutPresenter") ||
               Contains(el.type, L"PillButton") ||
               el.name == L"FileExplorerAddressBarGrid" ||
               el.name == L"FileExplorerSearchBox";
    }

    static bool IsChromeOrViewRoot(const TrackedWinUIElement& el) {
        return el.name == L"HomeViewRootGrid" ||
               el.name == L"GalleryRootGrid" ||
               el.name == L"DetailsViewControlRootGrid" ||
               el.name == L"DetailsViewThumbnail" ||
               el.name == L"NavigationBarControlGrid" ||
               el.name == L"CommandBarControlRootGrid" ||
               el.name == L"FileExplorerCommandBar" ||
               el.name == L"FileExplorerSecondaryCommandBar" ||
               el.name == L"TabContainer" ||
               el.name == L"TabContainerGrid" ||
               el.name == L"TabViewRootGrid" ||
               el.name == L"TabListView" ||
               el.name == L"PaneContentGrid" ||
               el.name == L"ContentGrid" ||
               Contains(el.type, L"CommandBarControl") ||
               Contains(el.type, L"NavigationBarControl") ||
               Contains(el.type, L"HomeView") ||
               Contains(el.type, L"HomePage") ||
               Contains(el.type, L"GalleryView") ||
               Contains(el.type, L"DetailsView") ||
               Contains(el.type, L"FileExplorerExtensions.") ||
               Contains(el.type, L"TabView") ||
               Contains(el.type, L"FolderViewIsland");
    }

    static TargetBrushKind ClassifyElementWithAncestors(const TapSession& session, const TrackedWinUIElement& el) {
        TrackedWinUIElement parentInfo{};
        auto pit = session.elements.find(el.parent);
        if (pit != session.elements.end()) parentInfo = pit->second;

        // Subtle hairline bottom border on command bar separating chrome from folder view
        if (el.name == L"CommandBarControlRootGrid") {
            return TargetBrushKind::CommandBarHairline;
        }

        // Sleek frosted glass capsules for Address Bar & Search Box
        if (el.name == L"FileExplorerAddressBarGrid") {
            return TargetBrushKind::GlassPillBgAndBorder;
        }
        if (el.name == L"BorderElement" &&
            (Contains(parentInfo.type, L"TextBox") || parentInfo.name == L"FileExplorerSearchBox")) {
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
            Contains(el.type, L"HomeView") ||
            Contains(el.type, L"GalleryViewControl") ||
            Contains(el.type, L"DetailsViewControl")) {
            return TargetBrushKind::TransparentBgAndBorder;
        }

        // Never wash out interactive buttons, list items, popups, tooltips, or flyouts
        if (IsProtectedInteractiveControl(el)) {
            return TargetBrushKind::None;
        }

        // Layout containers nested up to 3 hops inside chrome / Home / Gallery / Details / TabView
        bool isContainer =
            EndsWith(el.type, L"Grid") ||
            EndsWith(el.type, L"Border") ||
            EndsWith(el.type, L"Panel") ||
            EndsWith(el.type, L"ScrollViewer") ||
            EndsWith(el.type, L"ScrollContentPresenter") ||
            EndsWith(el.type, L"Canvas") ||
            EndsWith(el.type, L"ItemsRepeater") ||
            EndsWith(el.type, L"ListView") ||
            EndsWith(el.type, L"GridView") ||
            EndsWith(el.type, L"Page") ||
            EndsWith(el.type, L"UserControl") ||
            EndsWith(el.type, L"ContentControl") ||
            Contains(el.type, L"CommandBar") ||
            el.name == L"ScrollContentPresenter" ||
            el.name == L"LayoutRoot" ||
            el.name == L"RootGrid" ||
            el.name == L"ContentRoot";

        if (isContainer) {
            InstanceHandle ancHandle = el.parent;
            for (int depth = 0; depth < 3 && ancHandle != 0; ++depth) {
                auto ait = session.elements.find(ancHandle);
                if (ait == session.elements.end()) break;
                const TrackedWinUIElement& anc = ait->second;
                if (IsProtectedInteractiveControl(anc)) break;
                if (IsChromeOrViewRoot(anc)) {
                    return TargetBrushKind::TransparentBgAndBorder;
                }
                ancHandle = anc.parent;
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
        const std::shared_ptr<TapSession>& session,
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
                    session->styledCount.fetch_add(1, std::memory_order_relaxed);
                    m_modifiedProps.push_back(ModifiedWinUIProp{session->id, tid, handle, propIdx});
                }
                if (m_recentStyled.size() >= 24) {
                    m_recentStyled.erase(m_recentStyled.begin());
                }
                m_recentStyled.push_back(StyledDiagEntry{session->id, tid, info.name, info.type, propName, hr});
            }
            break;
        }
    }

    void ApplyBrushOnCurrentUiThread(
        const std::shared_ptr<TapSession>& session,
        InstanceHandle handle,
        const TrackedWinUIElement& info,
        TargetBrushKind kind) {

        IVisualTreeService3* vts = nullptr;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!session->alive.load(std::memory_order_relaxed) || !session->vts) return;
            vts = session->vts;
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
            SetNamedBrushProperty(session, vts, handle, info, chain, L"Background", transparent);
        } else if (kind == TargetBrushKind::TransparentBgAndBorder) {
            SetNamedBrushProperty(session, vts, handle, info, chain, L"Background", transparent);
            SetNamedBrushProperty(session, vts, handle, info, chain, L"BorderBrush", transparent);
        } else if (kind == TargetBrushKind::CommandBarHairline) {
            InstanceHandle hairline = light
                ? GetOrCreateSolidBrush(vts, t_brushes.lightHairline, L"#22000000")
                : GetOrCreateSolidBrush(vts, t_brushes.darkHairline, L"#1EFFFFFF");
            SetNamedBrushProperty(session, vts, handle, info, chain, L"Background", transparent);
            SetNamedBrushProperty(session, vts, handle, info, chain, L"BorderBrush", hairline);
        } else if (kind == TargetBrushKind::GlassPillBgAndBorder) {
            InstanceHandle pillBg = light
                ? GetOrCreateSolidBrush(vts, t_brushes.lightPillBg, L"#32FFFFFF")
                : GetOrCreateSolidBrush(vts, t_brushes.darkPillBg, L"#14FFFFFF");
            InstanceHandle pillBorder = light
                ? GetOrCreateSolidBrush(vts, t_brushes.lightPillBorder, L"#28000000")
                : GetOrCreateSolidBrush(vts, t_brushes.darkPillBorder, L"#1CFFFFFF");
            SetNamedBrushProperty(session, vts, handle, info, chain, L"Background", pillBg);
            SetNamedBrushProperty(session, vts, handle, info, chain, L"BorderBrush", pillBorder);
        } else if (kind == TargetBrushKind::SelectedTabFill) {
            InstanceHandle tabFill = light
                ? GetOrCreateSolidBrush(vts, t_brushes.lightTab, L"#45FFFFFF")
                : GetOrCreateSolidBrush(vts, t_brushes.darkTab, L"#20FFFFFF");
            SetNamedBrushProperty(session, vts, handle, info, chain, L"Fill", tabFill);
        }
    }

    mutable std::mutex m_mutex;
    std::atomic<bool> m_scanRequested{false};
    std::atomic<bool> m_scanning{false};
    std::atomic<int> m_probingEndpointIndex{0};
    std::atomic<bool> m_active{true};
    std::atomic<bool> m_isLightTheme{false};
    std::atomic<HRESULT> m_lastAttachHr{E_NOTIMPL};
    std::atomic<HRESULT> m_lastAdviseHr{E_NOTIMPL};

    uint64_t m_nextSessionId{0};
    std::unordered_map<uint64_t, std::shared_ptr<TapSession>> m_sessions;
    std::unordered_set<void*> m_liveVtsIdentities;
    std::unordered_set<int> m_liveEndpoints;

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
    const std::shared_ptr<TapSession>* pSession,
    ParentChildRelation relation,
    VisualElement element,
    VisualMutationType mutationType) {
    DWORD excCode = 0;
    void* excAddr = nullptr;
    __try {
        ExplorerXamlTapImpl::Instance().OnVisualTreeChange(*pSession, relation, element, mutationType);
    } __except (CaptureTapSehInfo(GetExceptionInformation(), &excCode, &excAddr)) {
        ExplorerXamlTapImpl::Instance().DisableOnFault(excCode, excAddr);
    }
}

HRESULT STDMETHODCALLTYPE WinUI3TreeCallback::OnVisualTreeChange(
    ParentChildRelation relation,
    VisualElement element,
    VisualMutationType mutationType) {
    std::shared_ptr<TapSession> session = LockSession();
    if (!session) return S_OK;
    InvokeVisualTreeChangeSafe(&session, relation, element, mutationType);
    return S_OK;
}

} // namespace

ExplorerXamlTap& ExplorerXamlTap::Instance() {
    static ExplorerXamlTap s_inst;
    return s_inst;
}

uint64_t ExplorerXamlTap::InitializeFromSite(IUnknown* pSite) {
    return ExplorerXamlTapImpl::Instance().InitializeFromSite(pSite);
}

void ExplorerXamlTap::DetachSession(uint64_t sessionId) {
    ExplorerXamlTapImpl::Instance().DetachSession(sessionId);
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
