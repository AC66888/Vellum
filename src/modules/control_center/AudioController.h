#pragma once

#include <windows.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <wrl/client.h>
#include <string>
#include <vector>

namespace lg {

struct AudioDeviceInfo {
    std::wstring id;
    std::wstring name;
    bool isDefault = false;
};

class AudioController {
public:
    AudioController();
    ~AudioController();

    AudioController(const AudioController&) = delete;
    AudioController& operator=(const AudioController&) = delete;

    bool Initialize(HWND notifyHwnd, UINT notifyMsg);
    void Shutdown();

    void RefreshDevices();
    float Volume() const { return m_volume; }
    bool IsMuted() const { return m_muted; }
    const std::vector<AudioDeviceInfo>& Devices() const { return m_devices; }

    void SetVolume(float scalar01);
    void ToggleMute();
    bool SetDefaultOutputDevice(const std::wstring& deviceId);

    void SyncFromEndpoint();

private:
    class VolumeCallback;

    bool BindDefaultEndpoint();
    void UnbindEndpoint();

    HWND m_notifyHwnd = nullptr;
    UINT m_notifyMsg = 0;

    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> m_enumerator;
    Microsoft::WRL::ComPtr<IMMDevice> m_defaultDevice;
    Microsoft::WRL::ComPtr<IAudioEndpointVolume> m_endpointVolume;
    Microsoft::WRL::ComPtr<VolumeCallback> m_callback;

    float m_volume = 0.5f;
    bool m_muted = false;
    std::vector<AudioDeviceInfo> m_devices;
};

} // namespace lg
