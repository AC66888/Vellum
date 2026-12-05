#include <windows.h>
#include <ocidl.h>
#include <oleauto.h>
#include <shlobj.h>
#include <xamlom.h>
#include <wrl/client.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Xaml.h>

#include <atomic>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace {

// {8F4D2A19-6C3E-4B8F-9A21-7E5C4D1B3F09}
constexpr CLSID kTaskbarTapClsid = {
    0x8f4d2a19, 0x6c3e, 0x4b8f, { 0x9a, 0x21, 0x7e, 0x5c, 0x4d, 0x1b, 0x3f, 0x09 }
};

constexpr wchar_t kRestoreEventName[] = L"Local\\LiquidGlass_TaskbarTap_Restore_Event";

std::atomic<long> g_moduleRefCount{ 0 };

struct HiddenUiEntry {
    InstanceHandle handle = 0;
    winrt::Windows::UI::Xaml::UIElement element{ nullptr };
};

void WriteTapStatus(const char* text) {
    PWSTR localAppData = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) && localAppData) {
        std::wstring dir = std::wstring(localAppData) + L"\\LiquidGlass";
        CoTaskMemFree(localAppData);
        CreateDirectoryW(dir.c_str(), nullptr);
        std::wstring path = dir + L"\\tap_status.txt";
        std::ofstream ofs(path, std::ios::app);
        if (ofs.is_open()) {
            ofs << text << "\n";
        }
    }
}

class TaskbarTapSite final : public IObjectWithSite, public IVisualTreeServiceCallback2 {
public:
    TaskbarTapSite() {
        g_moduleRefCount.fetch_add(1, std::memory_order_relaxed);
    }

    ~TaskbarTapSite() {
        StopWatcherAndRestore();
        g_moduleRefCount.fetch_sub(1, std::memory_order_relaxed);
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }
        *ppvObject = nullptr;
        if (IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(IObjectWithSite))) {
            *ppvObject = static_cast<IObjectWithSite*>(this);
        } else if (IsEqualIID(riid, __uuidof(IVisualTreeServiceCallback)) ||
                   IsEqualIID(riid, __uuidof(IVisualTreeServiceCallback2))) {
            *ppvObject = static_cast<IVisualTreeServiceCallback2*>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(m_refCount.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        long count = m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (count == 0) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(count);
    }

    // IObjectWithSite
    HRESULT STDMETHODCALLTYPE SetSite(IUnknown* pUnkSite) override {
        if (!pUnkSite) {
            StopWatcherAndRestore();
            std::lock_guard<std::mutex> lock(m_mutex);
            m_site.Reset();
            m_vts.Reset();
            m_xamlDiag.Reset();
            return S_OK;
        }

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_site = pUnkSite;
            m_vts.Reset();
            m_xamlDiag.Reset();
            pUnkSite->QueryInterface(IID_PPV_ARGS(&m_vts));
            pUnkSite->QueryInterface(IID_PPV_ARGS(&m_xamlDiag));
            m_restored.store(false, std::memory_order_release);
        }

        if (m_vts) {
            WriteTapStatus("SetSite: attached");
            m_vts->AdviseVisualTreeChange(this);
            StartWatcherThread();
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetSite(REFIID riid, void** ppvSite) override {
        if (!ppvSite) {
            return E_POINTER;
        }
        *ppvSite = nullptr;
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_site) {
            return E_FAIL;
        }
        return m_site->QueryInterface(riid, ppvSite);
    }

    // IVisualTreeServiceCallback（在 XAML UI 线程上触发，可直接调用 UIElement::Opacity）
    HRESULT STDMETHODCALLTYPE OnVisualTreeChange(
        ParentChildRelation /*relation*/,
        VisualElement element,
        VisualMutationType mutationType) override {
        if (m_restored.load(std::memory_order_acquire)) {
            return S_OK;
        }

        if (mutationType == Add) {
            if (IsTargetTaskbarBackground(element.Name)) {
                HideElement(element.Handle);
            }
        } else if (mutationType == Remove) {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (auto it = m_hidden.begin(); it != m_hidden.end(); ++it) {
                if (it->handle == element.Handle) {
                    m_hidden.erase(it);
                    break;
                }
            }
        }
        return S_OK;
    }

    // IVisualTreeServiceCallback2
    HRESULT STDMETHODCALLTYPE OnElementStateChanged(
        InstanceHandle /*element*/,
        VisualElementState /*elementState*/,
        LPCWSTR /*context*/) override {
        return S_OK;
    }

private:
    static bool IsTargetTaskbarBackground(const BSTR name) {
        if (!name) {
            return false;
        }
        return wcscmp(name, L"BackgroundFill") == 0 ||
               wcscmp(name, L"BackgroundStroke") == 0 ||
               wcscmp(name, L"TaskbarBackground") == 0 ||
               wcscmp(name, L"AcrylicBackdrop") == 0;
    }

    void HideElement(InstanceHandle handle) {
        Microsoft::WRL::ComPtr<IXamlDiagnostics> diag;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            diag = m_xamlDiag;
        }
        if (!diag || handle == 0) {
            return;
        }

        Microsoft::WRL::ComPtr<IInspectable> rawInsp;
        if (FAILED(diag->GetIInspectableFromHandle(handle, &rawInsp)) || !rawInsp) {
            return;
        }

        try {
            winrt::Windows::Foundation::IInspectable wfInsp{ rawInsp.Get(), winrt::take_ownership_from_abi };
            rawInsp.Detach();
            if (auto ui = wfInsp.try_as<winrt::Windows::UI::Xaml::UIElement>()) {
                ui.Opacity(0.0);
                std::lock_guard<std::mutex> lock(m_mutex);
                bool exists = false;
                for (const auto& item : m_hidden) {
                    if (item.handle == handle) {
                        exists = true;
                        break;
                    }
                }
                if (!exists) {
                    m_hidden.push_back(HiddenUiEntry{ handle, ui });
                    WriteTapStatus("HideElement: Opacity=0 OK");
                }
            }
        } catch (...) {
        }
    }

    void RestoreAllElements() {
        if (m_restored.exchange(true, std::memory_order_acq_rel)) {
            return;
        }

        Microsoft::WRL::ComPtr<IVisualTreeService3> vts;
        std::vector<HiddenUiEntry> toRestore;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            vts = m_vts;
            toRestore.swap(m_hidden);
        }

        for (auto& item : toRestore) {
            try {
                if (item.element) {
                    auto ui = item.element;
                    if (auto disp = ui.Dispatcher()) {
                        disp.RunAsync(
                            winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
                            [ui]() {
                                try {
                                    ui.Opacity(1.0);
                                } catch (...) {
                                }
                            });
                    } else {
                        ui.Opacity(1.0);
                    }
                }
            } catch (...) {
            }
        }

        if (vts) {
            vts->UnadviseVisualTreeChange(this);
        }
    }

    void StartWatcherThread() {
        if (m_watcherThread) {
            return;
        }
        AddRef();
        m_watcherThread = CreateThread(nullptr, 0, &TaskbarTapSite::WatcherProc, this, 0, nullptr);
        if (!m_watcherThread) {
            Release();
        }
    }

    void StopWatcherAndRestore() {
        RestoreAllElements();
        if (m_watcherThread) {
            HANDLE hEvt = OpenEventW(EVENT_MODIFY_STATE, FALSE, kRestoreEventName);
            if (hEvt) {
                SetEvent(hEvt);
                CloseHandle(hEvt);
            }
            if (GetCurrentThreadId() != GetThreadId(m_watcherThread)) {
                WaitForSingleObject(m_watcherThread, 1000);
            }
            CloseHandle(m_watcherThread);
            m_watcherThread = nullptr;
        }
    }

    static DWORD WINAPI WatcherProc(LPVOID param) {
        auto* self = static_cast<TaskbarTapSite*>(param);
        HANDLE hRestore = OpenEventW(SYNCHRONIZE, FALSE, kRestoreEventName);
        if (!hRestore) {
            hRestore = CreateEventW(nullptr, TRUE, FALSE, kRestoreEventName);
        }
        HANDLE hParent = nullptr;
        if (HWND bgHwnd = FindWindowW(L"LiquidGlassTaskbarGlassBg", nullptr)) {
            DWORD parentPid = 0;
            GetWindowThreadProcessId(bgHwnd, &parentPid);
            if (parentPid != 0 && parentPid != GetCurrentProcessId()) {
                hParent = OpenProcess(SYNCHRONIZE, FALSE, parentPid);
            }
        }
        HANDLE handles[2]{};
        DWORD count = 0;
        if (hRestore) handles[count++] = hRestore;
        if (hParent) handles[count++] = hParent;
        if (count > 0) {
            WaitForMultipleObjects(count, handles, FALSE, INFINITE);
        }
        if (hRestore) CloseHandle(hRestore);
        if (hParent) CloseHandle(hParent);
        self->RestoreAllElements();
        self->Release();
        return 0;
    }

    std::atomic<long> m_refCount{ 1 };
    std::atomic<bool> m_restored{ false };
    std::mutex m_mutex;
    Microsoft::WRL::ComPtr<IUnknown> m_site;
    Microsoft::WRL::ComPtr<IVisualTreeService3> m_vts;
    Microsoft::WRL::ComPtr<IXamlDiagnostics> m_xamlDiag;
    std::vector<HiddenUiEntry> m_hidden;
    HANDLE m_watcherThread = nullptr;
};

class TaskbarTapFactory final : public IClassFactory {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }
        *ppvObject = nullptr;
        if (IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(IClassFactory))) {
            *ppvObject = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(m_refCount.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        long count = m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (count == 0) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(count);
    }

    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppvObject) override {
        if (pUnkOuter) {
            return CLASS_E_NOAGGREGATION;
        }
        auto* site = new (std::nothrow) TaskbarTapSite();
        if (!site) {
            return E_OUTOFMEMORY;
        }
        HRESULT hr = site->QueryInterface(riid, ppvObject);
        site->Release();
        return hr;
    }

    HRESULT STDMETHODCALLTYPE LockServer(BOOL fLock) override {
        if (fLock) {
            g_moduleRefCount.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_moduleRefCount.fetch_sub(1, std::memory_order_relaxed);
        }
        return S_OK;
    }

private:
    std::atomic<long> m_refCount{ 1 };
};

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID /*lpvReserved*/) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinstDLL);
    }
    return TRUE;
}

extern "C" HRESULT STDAPICALLTYPE DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (!IsEqualCLSID(rclsid, kTaskbarTapClsid)) {
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    auto* factory = new (std::nothrow) TaskbarTapFactory();
    if (!factory) {
        return E_OUTOFMEMORY;
    }
    HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

extern "C" HRESULT STDAPICALLTYPE DllCanUnloadNow() {
    return g_moduleRefCount.load(std::memory_order_acquire) == 0 ? S_OK : S_FALSE;
}
