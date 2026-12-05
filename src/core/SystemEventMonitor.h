#pragma once

#include <windows.h>
#include <functional>

namespace lg {

class SystemEventMonitor {
public:
    struct Callbacks {
        std::function<void(bool isFullscreen)> onFullscreenChanged;
        std::function<void()> onDesktopShown;
        std::function<void()> onRunningAppsChanged;
        std::function<void(HWND fgHwnd)> onForegroundChanged;
    };

    SystemEventMonitor() = default;
    ~SystemEventMonitor();

    SystemEventMonitor(const SystemEventMonitor&) = delete;
    SystemEventMonitor& operator=(const SystemEventMonitor&) = delete;

    bool Initialize(Callbacks callbacks);
    void Shutdown();

    bool IsFullscreen() const { return m_isFullscreen; }
    void ReevaluateFullscreen();

private:
    static void CALLBACK WinEventProc(
        HWINEVENTHOOK hWinEventHook,
        DWORD event,
        HWND hwnd,
        LONG idObject,
        LONG idChild,
        DWORD idEventThread,
        DWORD dwmsEventTime);

    void HandleWinEvent(DWORD event, HWND hwnd, LONG idObject, LONG idChild);
    bool DetectFullscreenState() const;
    static bool IsDesktopHostWindow(HWND hwnd);
    static bool IsShellOrSystemWindow(HWND hwnd);

    static SystemEventMonitor* s_instance;

    Callbacks m_callbacks;
    HWINEVENTHOOK m_hookForeground = nullptr;
    HWINEVENTHOOK m_hookLocation = nullptr;
    HWINEVENTHOOK m_hookMoveSize = nullptr;
    HWINEVENTHOOK m_hookObjectLifecycle = nullptr;
    bool m_isFullscreen = false;
};

} // namespace lg
