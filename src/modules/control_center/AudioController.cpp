#include "modules/control_center/AudioController.h"

#include <initguid.h>
#include <mmreg.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propvarutil.h>
#include <algorithm>
#include <atomic>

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

} // namespace

class AudioController::VolumeCallback final : public IAudioEndpointVolumeCallback {
public:
    VolumeCallback(HWND hwnd, UINT msg)
        : m_hwnd(hwnd)
        , m_msg(msg) {}

    void Detach() { m_hwnd = nullptr; }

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
        HWND hwnd = m_hwnd;
        if (hwnd) {
            PostMessageW(hwnd, m_msg, 0, 0);
        }
        return S_OK;
    }

private:
    std::atomic<long> m_refCount{ 1 };
    HWND m_hwnd = nullptr;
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

    BindDefaultEndpoint();
    RefreshDevices();
    return true;
}

void AudioController::Shutdown() {
    UnbindEndpoint();
    m_enumerator.Reset();
    m_devices.clear();
    m_notifyHwnd = nullptr;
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

void AudioController::SetVolume(float scalar01) {
    m_volume = std::clamp(scalar01, 0.0f, 1.0f);
    if (m_endpointVolume) {
        if (m_muted && m_volume > 0.01f) {
            m_endpointVolume->SetMute(FALSE, nullptr);
            m_muted = false;
        }
        m_endpointVolume->SetMasterVolumeLevelScalar(m_volume, nullptr);
    }
}

void AudioController::ToggleMute() {
    if (!m_endpointVolume) {
        return;
    }
    m_muted = !m_muted;
    m_endpointVolume->SetMute(m_muted ? TRUE : FALSE, nullptr);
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
    return true;
}

} // namespace lg
