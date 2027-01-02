#pragma once

#include <windows.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <audiopolicy.h>
#include <wrl/client.h>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace lg {

struct AudioDeviceInfo {
    std::wstring id;
    std::wstring name;
    bool isDefault = false;
};

struct AppAudioSessionInfo {
    DWORD pid = 0;
    std::wstring name;
    float volume = 1.0f;
    bool muted = false;
    bool active = false;
};

class AudioController {
public:
    AudioController();
    ~AudioController();

    AudioController(const AudioController&) = delete;
    AudioController& operator=(const AudioController&) = delete;

    bool Initialize(HWND notifyHwnd, UINT notifyMsg);
    void Shutdown();

    void AddListener(void* token, std::function<void()> cb);
    void RemoveListener(void* token);
    void HandleHostNotify(WPARAM wParam);

    void RefreshDevices();
    void RefreshAppSessions();
    float Volume() const { return m_volume; }
    bool IsMuted() const { return m_muted; }
    const std::vector<AudioDeviceInfo>& Devices() const { return m_devices; }
    const std::vector<AppAudioSessionInfo>& AppSessions() const { return m_sessions; }

    void SetVolume(float scalar01);
    void ToggleMute();
    bool SetDefaultOutputDevice(const std::wstring& deviceId);
    bool SetAppSessionVolume(DWORD pid, float scalar01);
    bool ToggleAppSessionMute(DWORD pid);

    void SyncFromEndpoint();

private:
    class VolumeCallback;
    class DeviceNotificationClient;

    bool BindDefaultEndpoint();
    void UnbindEndpoint();
    void NotifyListeners();

    HWND m_notifyHwnd = nullptr;
    UINT m_notifyMsg = 0;

    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> m_enumerator;
    Microsoft::WRL::ComPtr<DeviceNotificationClient> m_deviceNotify;
    Microsoft::WRL::ComPtr<IMMDevice> m_defaultDevice;
    Microsoft::WRL::ComPtr<IAudioEndpointVolume> m_endpointVolume;
    Microsoft::WRL::ComPtr<VolumeCallback> m_callback;

    float m_volume = 0.5f;
    bool m_muted = false;
    std::vector<AudioDeviceInfo> m_devices;
    std::vector<AppAudioSessionInfo> m_sessions;
    std::vector<std::pair<void*, std::function<void()>>> m_listeners;
};

} // namespace lg
