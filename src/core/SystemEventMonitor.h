#pragma once

#include <windows.h>
#include <atomic>
#include <functional>

namespace lg {

class SystemEventMonitor {
public:
    struct Callbacks {
        std::function<void(bool isFullscreen)> onFullscreenChanged;
        std::function<void(HWND screenshotHwnd)> onScreenshotOverlayChanged;
        std::function<void()> onDesktopShown;
        std::function<void()> onRunningAppsChanged;
        std::function<void(HWND fgHwnd)> onForegroundChanged;
        // 返回 true 表示消费本次单按 Win 键（抑制原生开始菜单），false 表示放行给原生开始菜单
        std::function<bool()> onWinKeyTap;
    };

    SystemEventMonitor() = default;
    ~SystemEventMonitor();

    SystemEventMonitor(const SystemEventMonitor&) = delete;
    SystemEventMonitor& operator=(const SystemEventMonitor&) = delete;

    bool Initialize(Callbacks callbacks);
    void Shutdown();

    bool IsFullscreen() const { return m_isFullscreen; }
    void ReevaluateFullscreen();
    void HoldWinSummon();
    void SetWinKeyInterceptWanted(bool wanted);
    static bool IsStartMenuOrSearchWindow(HWND hwnd);
    static bool DismissStartMenuIfOpen();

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
    static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK DebounceWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    void SyncKeyboardHookState();
    void ApplyFullscreenState(bool nowFullscreen, bool rawFullscreen);
    bool DetectFullscreenState() const;
    static bool IsGameWindow(HWND hwnd, DWORD pid);
    HWND DetectScreenshotOverlay() const;
    static bool IsDesktopHostWindow(HWND hwnd);
    static bool IsShellOrSystemWindow(HWND hwnd);

    static SystemEventMonitor* s_instance;

    Callbacks m_callbacks;
    HWINEVENTHOOK m_hookForeground = nullptr;
    HWINEVENTHOOK m_hookLocation = nullptr;
    HWINEVENTHOOK m_hookMoveSize = nullptr;
    HWINEVENTHOOK m_hookObjectLifecycle = nullptr;
    HHOOK m_hookKeyboard = nullptr;
    static constexpr UINT_PTR kTimerFsExitDebounce = 0x7F01;
    static constexpr UINT kFsExitDebounceMs = 180;
    static constexpr UINT kMsgWinSummonToggle = WM_APP + 0x31;
    static constexpr UINT kMsgWinKeyPureTap = WM_APP + 0x32;
    HWND m_debounceHwnd = nullptr;
    bool m_isFullscreen = false;
    bool m_winSummoned = false;
    std::atomic<bool> m_rawFullscreenCached{ false };
    std::atomic<bool> m_winSummonedAtomic{ false };
    ULONGLONG m_winSummonedAtMs = 0;
    bool m_winKeyDown = false;
    bool m_winComboUsed = false;
    bool m_winKeyInterceptWanted = false;
    HWND m_screenshotOverlay = nullptr;
};

} // namespace lg
