// dll_main.cpp — Sweetsight.dll COM TAP entrypoints & module lifecycle

#include <windows.h>
#include <unknwn.h>
#include <ocidl.h>
#include <atomic>
#include <new>
#include <thread>

#include "common.h"
#include "diag_log.h"
#include "taskbar_module.h"
#include "explorer_module.h"
#include "explorer_xaml_tap.h"

HMODULE g_module = nullptr;
std::atomic<LONG> g_refCount{0};
UINT g_cmdMsg = 0;

namespace {

enum class TapKind {
    Taskbar,
    Explorer,
};

class SweetsightTapSite : public IObjectWithSite {
public:
    explicit SweetsightTapSite(TapKind kind) : m_kind(kind) {
        g_refCount.fetch_add(1, std::memory_order_relaxed);
    }
    ~SweetsightTapSite() {
        g_refCount.fetch_sub(1, std::memory_order_relaxed);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IObjectWithSite) {
            *ppv = static_cast<IObjectWithSite*>(this);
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

    HRESULT STDMETHODCALLTYPE SetSite(IUnknown* pUnkSite) override {
        m_site.Release();
        if (m_kind == TapKind::Explorer && !pUnkSite && m_explorerSessionId != 0) {
            ExplorerXamlTap::Instance().DetachSession(m_explorerSessionId);
            m_explorerSessionId = 0;
        }
        if (pUnkSite) {
            pUnkSite->QueryInterface(IID_IUnknown, reinterpret_cast<void**>(&m_site));
        }

        if (pUnkSite) {
            if (!IsSupportedWindows11()) {
                LogDiagEvent(L"ERROR", L"DllMain", L"Unsupported Windows build; Sweetsight requires Windows 11 (Build >= 22000)");
                return S_OK;
            }
            if (CircuitBreaker_IsSafeMode()) {
                return S_OK;
            }
            if (m_kind == TapKind::Taskbar) {
                if (!CircuitBreaker_IsTaskbarDisabled()) {
                    TaskbarController::Instance().InitializeFromSite(pUnkSite);
                }
                if (!CircuitBreaker_IsExplorerDisabled()) {
                    // Start File Explorer glass module asynchronously so Taskbar init has zero delay
                    std::thread([]() {
                        Sleep(150);
                        ExplorerController::Instance().Start();
                    }).detach();
                }
            } else {
                if (CircuitBreaker_IsExplorerDisabled()) {
                    return S_OK;
                }
                m_explorerSessionId = ExplorerXamlTap::Instance().InitializeFromSite(pUnkSite);
                std::thread([]() {
                    ExplorerController::Instance().Start();
                }).detach();
            }
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetSite(REFIID riid, void** ppvSite) override {
        if (!ppvSite) return E_POINTER;
        if (!m_site) {
            *ppvSite = nullptr;
            return E_FAIL;
        }
        return m_site->QueryInterface(riid, ppvSite);
    }

private:
    TapKind m_kind;
    uint64_t m_explorerSessionId{0};
    std::atomic<LONG> m_refs{1};

    struct SimpleComPtr {
        IUnknown* ptr{nullptr};
        ~SimpleComPtr() { Release(); }
        void Release() {
            if (ptr) {
                ptr->Release();
                ptr = nullptr;
            }
        }
        IUnknown** operator&() { return &ptr; }
        explicit operator bool() const { return ptr != nullptr; }
        IUnknown* operator->() const { return ptr; }
    } m_site;
};

class SweetsightClassFactory : public IClassFactory {
public:
    explicit SweetsightClassFactory(TapKind kind) : m_kind(kind) {
        g_refCount.fetch_add(1, std::memory_order_relaxed);
    }
    ~SweetsightClassFactory() {
        g_refCount.fetch_sub(1, std::memory_order_relaxed);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = static_cast<IClassFactory*>(this);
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

    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppvObject) override {
        if (!ppvObject) return E_POINTER;
        *ppvObject = nullptr;
        if (pUnkOuter) return CLASS_E_NOAGGREGATION;

        auto* obj = new (std::nothrow) SweetsightTapSite(m_kind);
        if (!obj) return E_OUTOFMEMORY;
        HRESULT hr = obj->QueryInterface(riid, ppvObject);
        obj->Release();
        return hr;
    }

    HRESULT STDMETHODCALLTYPE LockServer(BOOL fLock) override {
        if (fLock) g_refCount.fetch_add(1, std::memory_order_relaxed);
        else g_refCount.fetch_sub(1, std::memory_order_relaxed);
        return S_OK;
    }

private:
    TapKind m_kind;
    uint64_t m_explorerSessionId{0};
    std::atomic<LONG> m_refs{1};
};

} // namespace

BOOL WINAPI DllMain(HINSTANCE hInst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = hInst;
        g_cmdMsg = RegisterWindowMessageW(kSweetsightCmdMsgName);
        DisableThreadLibraryCalls(hInst);
    }
    return TRUE;
}

extern "C" HRESULT STDAPICALLTYPE DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;

    TapKind kind{};
    if (rclsid == CLSID_SweetsightTaskbarTap) {
        kind = TapKind::Taskbar;
    } else if (rclsid == CLSID_SweetsightExplorerTap) {
        kind = TapKind::Explorer;
    } else {
        return CLASS_E_CLASSNOTAVAILABLE;
    }

    auto* factory = new (std::nothrow) SweetsightClassFactory(kind);
    if (!factory) return E_OUTOFMEMORY;
    HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

extern "C" HRESULT STDAPICALLTYPE DllCanUnloadNow(void) {
    return (g_refCount.load(std::memory_order_relaxed) == 0) ? S_OK : S_FALSE;
}
