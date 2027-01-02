#include "modules/control_center/AudioController.h"

#include <initguid.h>
#include <mmreg.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propvarutil.h>
#include <psapi.h>
#include <algorithm>
#include <atomic>
#include <filesystem>

namespace lg {

namespace {

// Windows 标准 PolicyConfig COM 接口（用于纯原生切换默认音频输出设备）
struct __declspec(uuid("f8679f50-850a-41cf-9c72-430f290290c8")) IPolicyConfig : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, struct DeviceShareMode*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, struct DeviceShareMode*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR wszDeviceId, ERole eRole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};

constexpr CLSID kClsidPolicyConfigClient = {
    0x870af99c, 0x171d, 0x4f9e, { 0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9 }
};

std::wstring QueryProcessStemName(DWORD pid) {
    if (pid == 0) {
        return L"系统声音";
    }
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) {
        return L"应用 #" + std::to_wstring(pid);
    }
    wchar_t path[MAX_PATH]{};
    DWORD sz = MAX_PATH;
    std::wstring out;
    if (QueryFullProcessImageNameW(hp, 0, path, &sz) && sz > 0) {
        out = std::filesystem::path(path).stem().wstring();
    }
    CloseHandle(hp);
    return out.empty() ? (L"应用 #" + std::to_wstring(pid)) : out;
}

} // namespace

class AudioController::VolumeCallback final : public IAudioEndpointVolumeCallback {
public:
    VolumeCallback(HWND hwnd, UINT msg)
        : m_hwnd(hwnd)
        , m_msg(msg) {}

    void Detach() { m_hwnd.store(nullptr, std::memory_order_release); }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(++m_refCount);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        ULONG count = static_cast<ULONG>(--m_refCount);
        if (count == 0) {
            delete this;
        }
        return count;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, VOID** ppv) override {
        if (!ppv) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioEndpointVolumeCallback)) {
            *ppv = static_cast<IAudioEndpointVolumeCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnNotify(PAUDIO_VOLUME_NOTIFICATION_DATA /*pNotify*/) override {
        HWND hwnd = m_hwnd.load(std::memory_order_acquire);
        if (hwnd && IsWindow(hwnd)) {
            PostMessageW(hwnd, m_msg, 0, 0);
        }
        return S_OK;
    }

private:
    std::atomic<long> m_refCount{ 1 };
    std::atomic<HWND> m_hwnd{ nullptr };
    UINT m_msg = 0;
};

// 监听热插拔与默认音频设备切换，彻底解决插拔耳机后音量滑块仍绑定旧设备的问题
class AudioController::DeviceNotificationClient final : public IMMNotificationClient {
public:
    DeviceNotificationClient(HWND hwnd, UINT msg)
        : m_hwnd(hwnd)
        , m_msg(msg) {}

    void Detach() { m_hwnd.store(nullptr, std::memory_order_release); }

    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++m_refCount); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG count = static_cast<ULONG>(--m_refCount);
        if (count == 0) delete this;
        return count;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, VOID** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *ppv = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { Notify(1); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { Notify(1); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { Notify(1); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && (role == eConsole || role == eMultimedia)) {
            Notify(1);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    void Notify(WPARAM kind) {
        HWND hwnd = m_hwnd.load(std::memory_order_acquire);
        if (hwnd && IsWindow(hwnd)) {
            PostMessageW(hwnd, m_msg, kind, 0);
        }
    }

    std::atomic<long> m_refCount{ 1 };
    std::atomic<HWND> m_hwnd{ nullptr };
    UINT m_msg = 0;
};

AudioController::AudioController() = default;

AudioController::~AudioController() {
    Shutdown();
}

bool AudioController::Initialize(HWND notifyHwnd, UINT notifyMsg) {
    Shutdown();
    m_notifyHwnd = notifyHwnd;
    m_notifyMsg = notifyMsg;

    HRESULT hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator),
        nullptr,
        CLSCTX_ALL,
        IID_PPV_ARGS(&m_enumerator));
    if (FAILED(hr)) {
        return false;
    }

    m_deviceNotify.Attach(new DeviceNotificationClient(m_notifyHwnd, m_notifyMsg));
    m_enumerator->RegisterEndpointNotificationCallback(m_deviceNotify.Get());

    BindDefaultEndpoint();
    RefreshDevices();
    return true;
}

void AudioController::Shutdown() {
    UnbindEndpoint();
    if (m_enumerator && m_deviceNotify) {
        m_deviceNotify->Detach();
        m_enumerator->UnregisterEndpointNotificationCallback(m_deviceNotify.Get());
    }
    m_deviceNotify.Reset();
    m_enumerator.Reset();
    m_devices.clear();
    m_sessions.clear();
    m_notifyHwnd = nullptr;
}

void AudioController::AddListener(void* token, std::function<void()> cb) {
    RemoveListener(token);
    if (token && cb) {
        m_listeners.emplace_back(token, std::move(cb));
    }
}

void AudioController::RemoveListener(void* token) {
    m_listeners.erase(
        std::remove_if(m_listeners.begin(), m_listeners.end(),
                       [token](const auto& p) { return p.first == token; }),
        m_listeners.end());
}

void AudioController::NotifyListeners() {
    auto copy = m_listeners;
    for (const auto& [tok, fn] : copy) {
        if (fn) fn();
    }
}

void AudioController::HandleHostNotify(WPARAM wParam) {
    if (wParam == 1) {
        BindDefaultEndpoint();
        RefreshDevices();
    } else {
        SyncFromEndpoint();
    }
    NotifyListeners();
}

bool AudioController::BindDefaultEndpoint() {
    UnbindEndpoint();
    if (!m_enumerator) {
        return false;
    }

    if (FAILED(m_enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &m_defaultDevice)) || !m_defaultDevice) {
        return false;
    }
    if (FAILED(m_defaultDevice->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                         reinterpret_cast<void**>(m_endpointVolume.GetAddressOf())))) {
        m_defaultDevice.Reset();
        return false;
    }

    m_callback.Attach(new VolumeCallback(m_notifyHwnd, m_notifyMsg));
    m_endpointVolume->RegisterControlChangeNotify(m_callback.Get());
    SyncFromEndpoint();
    return true;
}

void AudioController::UnbindEndpoint() {
    if (m_endpointVolume && m_callback) {
        m_callback->Detach();
        m_endpointVolume->UnregisterControlChangeNotify(m_callback.Get());
    }
    m_callback.Reset();
    m_endpointVolume.Reset();
    m_defaultDevice.Reset();
}

void AudioController::SyncFromEndpoint() {
    if (!m_endpointVolume) {
        return;
    }
    float vol = m_volume;
    if (SUCCEEDED(m_endpointVolume->GetMasterVolumeLevelScalar(&vol))) {
        m_volume = std::clamp(vol, 0.0f, 1.0f);
    }
    BOOL muted = FALSE;
    if (SUCCEEDED(m_endpointVolume->GetMute(&muted))) {
        m_muted = (muted != FALSE);
    }
}

void AudioController::RefreshDevices() {
    m_devices.clear();
    if (!m_enumerator) {
        return;
    }

    std::wstring defaultId;
    if (m_defaultDevice) {
        LPWSTR rawId = nullptr;
        if (SUCCEEDED(m_defaultDevice->GetId(&rawId)) && rawId) {
            defaultId = rawId;
            CoTaskMemFree(rawId);
        }
    }

    Microsoft::WRL::ComPtr<IMMDeviceCollection> collection;
    if (FAILED(m_enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection)) || !collection) {
        return;
    }

    UINT count = 0;
    collection->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
        Microsoft::WRL::ComPtr<IMMDevice> dev;
        if (FAILED(collection->Item(i, &dev)) || !dev) {
            continue;
        }
        LPWSTR rawId = nullptr;
        if (FAILED(dev->GetId(&rawId)) || !rawId) {
            continue;
        }
        std::wstring id(rawId);
        CoTaskMemFree(rawId);

        std::wstring name = L"音频设备";
        Microsoft::WRL::ComPtr<IPropertyStore> props;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
                name = pv.pwszVal;
            }
            PropVariantClear(&pv);
        }

        AudioDeviceInfo info;
        info.isDefault = (!defaultId.empty() && id == defaultId);
        info.id = std::move(id);
        info.name = std::move(name);
        m_devices.push_back(std::move(info));
    }
}

void AudioController::RefreshAppSessions() {
    m_sessions.clear();
    if (!m_defaultDevice) {
        return;
    }

    Microsoft::WRL::ComPtr<IAudioSessionManager2> mgr;
    if (FAILED(m_defaultDevice->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                         reinterpret_cast<void**>(mgr.GetAddressOf()))) || !mgr) {
        return;
    }

    Microsoft::WRL::ComPtr<IAudioSessionEnumerator> enumerator;
    if (FAILED(mgr->GetSessionEnumerator(&enumerator)) || !enumerator) {
        return;
    }

    int count = 0;
    enumerator->GetCount(&count);
    for (int i = 0; i < count; ++i) {
        Microsoft::WRL::ComPtr<IAudioSessionControl> ctrl;
        if (FAILED(enumerator->GetSession(i, &ctrl)) || !ctrl) continue;

        AudioSessionState state = AudioSessionStateExpired;
        if (FAILED(ctrl->GetState(&state)) || state == AudioSessionStateExpired) continue;

        Microsoft::WRL::ComPtr<IAudioSessionControl2> ctrl2;
        if (FAILED(ctrl.As(&ctrl2)) || !ctrl2) continue;
        if (ctrl2->IsSystemSoundsSession() == S_OK) continue;

        DWORD pid = 0;
        ctrl2->GetProcessId(&pid);
        if (pid == 0 || pid == GetCurrentProcessId()) continue;

        Microsoft::WRL::ComPtr<ISimpleAudioVolume> sav;
        if (FAILED(ctrl.As(&sav)) || !sav) continue;

        float vol = 1.0f;
        BOOL muted = FALSE;
        sav->GetMasterVolume(&vol);
        sav->GetMute(&muted);

        // 按 PID 去重（优先保留 Active 会话）
        auto existing = std::find_if(m_sessions.begin(), m_sessions.end(),
                                     [pid](const AppAudioSessionInfo& s) { return s.pid == pid; });
        if (existing != m_sessions.end()) {
            if (state == AudioSessionStateActive) {
                existing->active = true;
                existing->volume = std::clamp(vol, 0.0f, 1.0f);
                existing->muted = (muted != FALSE);
            }
            continue;
        }

        AppAudioSessionInfo info;
        info.pid = pid;
        info.name = QueryProcessStemName(pid);
        info.volume = std::clamp(vol, 0.0f, 1.0f);
        info.muted = (muted != FALSE);
        info.active = (state == AudioSessionStateActive);
        m_sessions.push_back(std::move(info));
    }

    std::sort(m_sessions.begin(), m_sessions.end(), [](const AppAudioSessionInfo& a, const AppAudioSessionInfo& b) {
        if (a.active != b.active) return a.active;
        return a.name < b.name;
    });
}

bool AudioController::SetAppSessionVolume(DWORD pid, float scalar01) {
    if (!m_defaultDevice || pid == 0) return false;
    scalar01 = std::clamp(scalar01, 0.0f, 1.0f);

    Microsoft::WRL::ComPtr<IAudioSessionManager2> mgr;
    if (FAILED(m_defaultDevice->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                         reinterpret_cast<void**>(mgr.GetAddressOf()))) || !mgr) {
        return false;
    }
    Microsoft::WRL::ComPtr<IAudioSessionEnumerator> enumerator;
    if (FAILED(mgr->GetSessionEnumerator(&enumerator)) || !enumerator) return false;

    int count = 0;
    enumerator->GetCount(&count);
    bool changed = false;
    for (int i = 0; i < count; ++i) {
        Microsoft::WRL::ComPtr<IAudioSessionControl> ctrl;
        Microsoft::WRL::ComPtr<IAudioSessionControl2> ctrl2;
        Microsoft::WRL::ComPtr<ISimpleAudioVolume> sav;
        DWORD spid = 0;
        if (SUCCEEDED(enumerator->GetSession(i, &ctrl)) && ctrl &&
            SUCCEEDED(ctrl.As(&ctrl2)) && ctrl2 &&
            SUCCEEDED(ctrl2->GetProcessId(&spid)) && spid == pid &&
            SUCCEEDED(ctrl.As(&sav)) && sav) {
            if (scalar01 > 0.01f) {
                sav->SetMute(FALSE, nullptr);
            }
            if (SUCCEEDED(sav->SetMasterVolume(scalar01, nullptr))) {
                changed = true;
            }
        }
    }
    for (auto& s : m_sessions) {
        if (s.pid == pid) {
            s.volume = scalar01;
            if (scalar01 > 0.01f) s.muted = false;
        }
    }
    return changed;
}

bool AudioController::ToggleAppSessionMute(DWORD pid) {
    if (!m_defaultDevice || pid == 0) return false;

    bool targetMute = true;
    for (const auto& s : m_sessions) {
        if (s.pid == pid) {
            targetMute = !s.muted;
            break;
        }
    }

    Microsoft::WRL::ComPtr<IAudioSessionManager2> mgr;
    if (FAILED(m_defaultDevice->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                         reinterpret_cast<void**>(mgr.GetAddressOf()))) || !mgr) {
        return false;
    }
    Microsoft::WRL::ComPtr<IAudioSessionEnumerator> enumerator;
    if (FAILED(mgr->GetSessionEnumerator(&enumerator)) || !enumerator) return false;

    int count = 0;
    enumerator->GetCount(&count);
    bool changed = false;
    for (int i = 0; i < count; ++i) {
        Microsoft::WRL::ComPtr<IAudioSessionControl> ctrl;
        Microsoft::WRL::ComPtr<IAudioSessionControl2> ctrl2;
        Microsoft::WRL::ComPtr<ISimpleAudioVolume> sav;
        DWORD spid = 0;
        if (SUCCEEDED(enumerator->GetSession(i, &ctrl)) && ctrl &&
            SUCCEEDED(ctrl.As(&ctrl2)) && ctrl2 &&
            SUCCEEDED(ctrl2->GetProcessId(&spid)) && spid == pid &&
            SUCCEEDED(ctrl.As(&sav)) && sav) {
            if (SUCCEEDED(sav->SetMute(targetMute ? TRUE : FALSE, nullptr))) {
                changed = true;
            }
        }
    }
    for (auto& s : m_sessions) {
        if (s.pid == pid) s.muted = targetMute;
    }
    return changed;
}

void AudioController::SetVolume(float scalar01) {
    m_volume = std::clamp(scalar01, 0.0f, 1.0f);
    if (m_endpointVolume) {
        if (m_muted && m_volume > 0.01f) {
            m_endpointVolume->SetMute(FALSE, nullptr);
            m_muted = false;
        }
        m_endpointVolume->SetMasterVolumeLevelScalar(m_volume, nullptr);
    }
    NotifyListeners();
}

void AudioController::ToggleMute() {
    if (!m_endpointVolume) {
        return;
    }
    m_muted = !m_muted;
    m_endpointVolume->SetMute(m_muted ? TRUE : FALSE, nullptr);
    NotifyListeners();
}

bool AudioController::SetDefaultOutputDevice(const std::wstring& deviceId) {
    if (deviceId.empty()) {
        return false;
    }
    Microsoft::WRL::ComPtr<IPolicyConfig> policy;
    HRESULT hr = CoCreateInstance(kClsidPolicyConfigClient, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&policy));
    if (FAILED(hr) || !policy) {
        return false;
    }

    policy->SetDefaultEndpoint(deviceId.c_str(), eConsole);
    policy->SetDefaultEndpoint(deviceId.c_str(), eMultimedia);
    policy->SetDefaultEndpoint(deviceId.c_str(), eCommunications);

    BindDefaultEndpoint();
    RefreshDevices();
    NotifyListeners();
    return true;
}

} // namespace lg
