#pragma once

#include <windows.h>
#include <memory>
#include <vector>

#include "core/ConfigManager.h"
#include "core/GraphicsDevice.h"
#include "core/IconCache.h"
#include "core/IModule.h"
#include "core/MailService.h"
#include "core/MediaService.h"
#include "core/QuotaService.h"
#include "core/ScreenTimeService.h"
#include "core/SecretStore.h"
#include "core/SystemEventMonitor.h"
#include "core/TrayIcon.h"
#include "core/VSyncScheduler.h"

namespace lg {

class AppContext {
public:
    static constexpr UINT kRenderFrameMsg = WM_APP + 102;

    AppContext() = default;
    ~AppContext();

    AppContext(const AppContext&) = delete;
    AppContext& operator=(const AppContext&) = delete;

    bool Initialize(HINSTANCE hInstance);
    void Shutdown();

    bool RegisterModule(std::unique_ptr<IModule> module);
    void SetWidgetTrayHandlers(
        std::function<bool()> isClockEnabled,
        std::function<bool()> isMusicEnabled,
        std::function<void()> onToggleClock,
        std::function<void()> onToggleMusic);
    void SetIslandTrayHandlers(
        std::function<bool()> isIslandEnabled,
        std::function<void()> onToggleIsland);
    void SetStatusBarTrayHandlers(
        std::function<bool()> isStatusBarEnabled,
        std::function<void()> onToggleStatusBar);
    void SetQuickPanelHandlers(
        std::function<void()> onToggleControlCenter,
        std::function<void()> onToggleLauncher,
        std::function<void()> onToggleSettings);
    void ToggleControlCenter();
    void ToggleLauncher();
    void ToggleSettings();
    void SetSystemTaskbarHidden(bool hidden);
    void ForceRestoreSystemTaskbar();
    void RequestFrame();
    void TrimProcessMemory();
    void HandleDeviceLost();

    HINSTANCE Instance() const { return m_hInstance; }
    HWND HostHwnd() const { return m_hostHwnd; }
    GraphicsDevice& Graphics() { return m_graphics; }
    ConfigManager& ConfigMgr() { return m_config; }
    IconCache& Icons() { return m_icons; }
    MediaService& Media() { return m_media; }
    ScreenTimeService& ScreenTime() { return m_screenTime; }
    SecretStore& Secrets() { return m_secrets; }
    QuotaService& Quota() { return m_quota; }
    MailService& Mail() { return m_mail; }
    VSyncScheduler& Scheduler() { return m_scheduler; }
    bool IsLightTheme() const { return m_isLightTheme; }
    bool IsFullscreen() const { return m_monitor.IsFullscreen(); }

private:
    static LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleHostMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    void ProcessRenderFrame();

    HINSTANCE m_hInstance = nullptr;
    HWND m_hostHwnd = nullptr;

    GraphicsDevice m_graphics;
    ConfigManager m_config;
    IconCache m_icons;
    MediaService m_media;
    ScreenTimeService m_screenTime;
    SecretStore m_secrets;
    QuotaService m_quota;
    MailService m_mail;
    SystemEventMonitor m_monitor;
    HPOWERNOTIFY m_powerNotify = nullptr;
    bool m_wtsRegistered = false;
    TrayIcon m_tray;
    VSyncScheduler m_scheduler;

    std::vector<std::unique_ptr<IModule>> m_modules;
    std::function<bool()> m_isIslandEnabled;
    std::function<void()> m_onToggleIsland;
    std::function<bool()> m_isStatusBarEnabled;
    std::function<void()> m_onToggleStatusBar;
    std::function<void()> m_onToggleControlCenter;
    std::function<void()> m_onToggleLauncher;
    std::function<void()> m_onToggleSettings;
    std::function<bool()> m_isClockWidgetEnabled;
    std::function<bool()> m_isMusicWidgetEnabled;
    std::function<void()> m_onToggleClockWidget;
    std::function<void()> m_onToggleMusicWidget;
    bool m_isLightTheme = false;
    LARGE_INTEGER m_qpcFreq{};
    LARGE_INTEGER m_lastFrameTime{};
    bool m_hasLastFrameTime = false;
};

} // namespace lg
