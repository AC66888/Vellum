#include "core/AppContext.h"
#include "core/DesktopHelper.h"

#include <psapi.h>
#include <wtsapi32.h>
#include <algorithm>

namespace lg {

namespace {
constexpr wchar_t kHostClassName[] = L"LiquidGlassHostWindow";
constexpr int kHotKeyLauncher = 9001;
} // namespace

AppContext::~AppContext() {
    Shutdown();
}

bool AppContext::Initialize(HINSTANCE hInstance) {
    m_hInstance = hInstance;
    QueryPerformanceFrequency(&m_qpcFreq);

    m_config.Load();
    m_secrets.Load();
    DesktopHelper::InstallTaskbarSafetyHooks();
    if (m_config.Config().hideSystemTaskbar) {
        DesktopHelper::SetSystemTaskbarHidden(true);
    }
    // 同步开机自启状态（以系统注册表或配置为准）
    if (m_config.Config().autoStart != DesktopHelper::IsAutoStartEnabled()) {
        DesktopHelper::SetAutoStartEnabled(m_config.Config().autoStart);
    }
    m_isLightTheme = DesktopHelper::IsSystemLightTheme();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &AppContext::HostWndProc;
    wc.hInstance = m_hInstance;
    wc.lpszClassName = kHostClassName;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    // 不可见顶层宿主窗（接收 WM_SETTINGCHANGE / WM_DISPLAYCHANGE / 托盘回调 / VSync 帧消息）
    m_hostHwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kHostClassName,
        L"LiquidGlassHost",
        WS_POPUP,
        0, 0, 0, 0,
        nullptr,
        nullptr,
        m_hInstance,
        this);
    if (!m_hostHwnd) {
        return false;
    }

    if (!m_graphics.Initialize()) {
        return false;
    }

    m_media.Initialize(m_graphics, m_hostHwnd, m_config.Config().onlineLyricsEnabled);
    m_screenTime.Initialize();
    m_quota.Initialize(m_hostHwnd, m_config, m_secrets);
    m_mail.Initialize(m_hostHwnd, m_config, m_secrets);
    m_wtsRegistered = WTSRegisterSessionNotification(m_hostHwnd, NOTIFY_FOR_THIS_SESSION) != FALSE;
    m_powerNotify = RegisterPowerSettingNotification(m_hostHwnd, &GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_WINDOW_HANDLE);

    if (!m_scheduler.Initialize(m_hostHwnd, kRenderFrameMsg)) {
        return false;
    }

    SystemEventMonitor::Callbacks monCb;
    monCb.onFullscreenChanged = [this](bool isFullscreen) {
        m_scheduler.SetSuspended(isFullscreen);
        m_hasLastFrameTime = false;
        for (auto& mod : m_modules) {
            mod->OnFullscreenChanged(isFullscreen);
        }
    };
    monCb.onDesktopShown = [this]() {
        for (auto& mod : m_modules) {
            mod->OnDesktopShown();
        }
    };
    monCb.onRunningAppsChanged = [this]() {
        for (auto& mod : m_modules) {
            mod->OnRunningAppsChanged();
        }
    };
    monCb.onForegroundChanged = [this](HWND fgHwnd) {
        m_screenTime.OnForegroundChanged(fgHwnd);
    };
    m_monitor.Initialize(std::move(monCb));

    TrayIcon::Callbacks trayCb;
    trayCb.onOpenSettings = [this]() { ToggleSettings(); };
    trayCb.onOpenControlCenter = [this]() { ToggleControlCenter(); };
    trayCb.onOpenLauncher = [this]() { ToggleLauncher(); };
    trayCb.isIslandEnabled = [this]() {
        return m_isIslandEnabled ? m_isIslandEnabled() : false;
    };
    trayCb.onToggleIsland = [this]() {
        if (m_onToggleIsland) {
            m_onToggleIsland();
        }
    };
    trayCb.isStatusBarEnabled = [this]() {
        return m_isStatusBarEnabled ? m_isStatusBarEnabled() : false;
    };
    trayCb.onToggleStatusBar = [this]() {
        if (m_onToggleStatusBar) {
            m_onToggleStatusBar();
        }
    };
    trayCb.isClockWidgetEnabled = [this]() {
        return m_isClockWidgetEnabled ? m_isClockWidgetEnabled() : false;
    };
    trayCb.isMusicWidgetEnabled = [this]() {
        return m_isMusicWidgetEnabled ? m_isMusicWidgetEnabled() : false;
    };
    trayCb.onToggleClockWidget = [this]() {
        if (m_onToggleClockWidget) {
            m_onToggleClockWidget();
        }
    };
    trayCb.onToggleMusicWidget = [this]() {
        if (m_onToggleMusicWidget) {
            m_onToggleMusicWidget();
        }
    };
    trayCb.onToggleDesktopIcons = []() {
        DesktopHelper::ToggleDesktopIcons();
    };
    trayCb.isTaskbarHidden = [this]() {
        return m_config.Config().hideSystemTaskbar;
    };
    trayCb.onToggleTaskbarHidden = [this]() {
        SetSystemTaskbarHidden(!m_config.Config().hideSystemTaskbar);
    };
    trayCb.onForceRestoreTaskbar = [this]() {
        ForceRestoreSystemTaskbar();
    };
    trayCb.onToggleAutoStart = [this]() {
        bool next = !DesktopHelper::IsAutoStartEnabled();
        if (DesktopHelper::SetAutoStartEnabled(next)) {
            m_config.Config().autoStart = next;
            m_config.Save();
        }
    };
    trayCb.onExit = []() {
        PostQuitMessage(0);
    };
    m_tray.Initialize(m_hostHwnd, std::move(trayCb));

    // 注册全局热键 Alt+Space 呼出极速应用搜索
    RegisterHotKey(m_hostHwnd, kHotKeyLauncher, MOD_ALT | MOD_NOREPEAT, VK_SPACE);

    return true;
}

void AppContext::Shutdown() {
    // 退出前无条件恢复系统任务栏，确保绝不丢失任务栏
    DesktopHelper::RestoreSystemTaskbar();

    m_scheduler.Shutdown();
    m_monitor.Shutdown();
    m_tray.Shutdown();

    for (auto it = m_modules.rbegin(); it != m_modules.rend(); ++it) {
        (*it)->Shutdown();
    }
    m_modules.clear();

    m_icons.Clear();
    m_mail.Shutdown();
    m_quota.Shutdown();
    m_media.Shutdown();
    m_screenTime.Shutdown();
    m_graphics.Shutdown();

    if (m_powerNotify) {
        UnregisterPowerSettingNotification(m_powerNotify);
        m_powerNotify = nullptr;
    }
    if (m_hostHwnd) {
        if (m_wtsRegistered) {
            WTSUnRegisterSessionNotification(m_hostHwnd);
            m_wtsRegistered = false;
        }
        UnregisterHotKey(m_hostHwnd, kHotKeyLauncher);
        DestroyWindow(m_hostHwnd);
        m_hostHwnd = nullptr;
    }
}

bool AppContext::RegisterModule(std::unique_ptr<IModule> module) {
    if (!module || !module->Init(*this)) {
        return false;
    }
    if (m_monitor.IsFullscreen()) {
        module->OnFullscreenChanged(true);
    }
    m_modules.push_back(std::move(module));
    return true;
}

void AppContext::SetWidgetTrayHandlers(
    std::function<bool()> isClockEnabled,
    std::function<bool()> isMusicEnabled,
    std::function<void()> onToggleClock,
    std::function<void()> onToggleMusic) {
    m_isClockWidgetEnabled = std::move(isClockEnabled);
    m_isMusicWidgetEnabled = std::move(isMusicEnabled);
    m_onToggleClockWidget = std::move(onToggleClock);
    m_onToggleMusicWidget = std::move(onToggleMusic);
}

void AppContext::SetIslandTrayHandlers(
    std::function<bool()> isIslandEnabled,
    std::function<void()> onToggleIsland) {
    m_isIslandEnabled = std::move(isIslandEnabled);
    m_onToggleIsland = std::move(onToggleIsland);
}

void AppContext::SetStatusBarTrayHandlers(
    std::function<bool()> isStatusBarEnabled,
    std::function<void()> onToggleStatusBar) {
    m_isStatusBarEnabled = std::move(isStatusBarEnabled);
    m_onToggleStatusBar = std::move(onToggleStatusBar);
}

void AppContext::SetQuickPanelHandlers(
    std::function<void()> onToggleControlCenter,
    std::function<void()> onToggleLauncher,
    std::function<void()> onToggleSettings) {
    m_onToggleControlCenter = std::move(onToggleControlCenter);
    m_onToggleLauncher = std::move(onToggleLauncher);
    m_onToggleSettings = std::move(onToggleSettings);
}

void AppContext::ToggleControlCenter() {
    if (m_onToggleControlCenter) {
        m_onToggleControlCenter();
    }
}

void AppContext::ToggleLauncher() {
    if (m_onToggleLauncher) {
        m_onToggleLauncher();
    }
}

void AppContext::ToggleSettings() {
    if (m_onToggleSettings) {
        m_onToggleSettings();
    }
}

void AppContext::SetSystemTaskbarHidden(bool hidden) {
    m_config.Config().hideSystemTaskbar = hidden;
    DesktopHelper::SetSystemTaskbarHidden(hidden);
    m_config.Save();
    for (auto& mod : m_modules) {
        mod->OnDisplayChanged();
    }
    RequestFrame();
}

void AppContext::ForceRestoreSystemTaskbar() {
    m_config.Config().hideSystemTaskbar = false;
    DesktopHelper::RestoreSystemTaskbar();
    m_config.Save();
    for (auto& mod : m_modules) {
        mod->OnDisplayChanged();
    }
    RequestFrame();
}

void AppContext::RequestFrame() {
    if (m_scheduler.CurrentState() == VSyncScheduler::State::Idle) {
        m_hasLastFrameTime = false;
    }
    m_scheduler.RequestFrame();
}

void AppContext::TrimProcessMemory() {
    m_graphics.TrimMemory();
    EmptyWorkingSet(GetCurrentProcess());
}

void AppContext::HandleDeviceLost() {
    for (auto& mod : m_modules) {
        mod->OnDeviceLost();
    }
    m_icons.Clear();
    m_media.OnDeviceLost();
    if (m_graphics.Recreate()) {
        m_media.OnDeviceRestored();
        for (auto& mod : m_modules) {
            mod->OnDeviceRestored();
        }
        RequestFrame();
    }
}

LRESULT CALLBACK AppContext::HostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    AppContext* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<AppContext*>(cs->lpCreateParams);
        if (self) {
            self->m_hostHwnd = hwnd;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<AppContext*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self) {
        return self->HandleHostMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT AppContext::HandleHostMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case TrayIcon::kTrayCallbackMsg:
        m_tray.HandleMessage(lParam);
        return 0;

    case MediaService::kMsgMediaServiceUpdate:
        m_media.OnHostMessage();
        return 0;

    case QuotaService::kMsgQuotaUpdated:
        m_quota.OnHostMessage();
        return 0;

    case MailService::kMsgMailUpdated:
        m_mail.OnHostMessage();
        return 0;

    case WM_WTSSESSION_CHANGE:
        if (wParam == WTS_SESSION_LOCK) {
            m_screenTime.SetPaused(true);
        } else if (wParam == WTS_SESSION_UNLOCK) {
            m_screenTime.SetPaused(false);
        }
        return 0;

    case WM_POWERBROADCAST:
        if (wParam == PBT_POWERSETTINGCHANGE && lParam != 0) {
            auto* setting = reinterpret_cast<POWERBROADCAST_SETTING*>(lParam);
            if (setting->PowerSetting == GUID_CONSOLE_DISPLAY_STATE && setting->DataLength >= sizeof(DWORD)) {
                DWORD st = *reinterpret_cast<const DWORD*>(setting->Data);
                m_screenTime.SetPaused(st == 0);
            }
        }
        return TRUE;

    case WM_HOTKEY:
        if (static_cast<int>(wParam) == kHotKeyLauncher) {
            ToggleLauncher();
        }
        return 0;

    case kRenderFrameMsg:
        ProcessRenderFrame();
        return 0;

    case WM_SETTINGCHANGE: {
        if (wParam == SPI_SETDESKWALLPAPER) {
            m_graphics.RefreshBlurredWallpaper();
            RequestFrame();
        }
        bool nowLight = DesktopHelper::IsSystemLightTheme();
        if (nowLight != m_isLightTheme) {
            m_isLightTheme = nowLight;
            for (auto& mod : m_modules) {
                mod->OnThemeChanged(m_isLightTheme);
            }
            RequestFrame();
        }
        return 0;
    }

    case WM_QUERYENDSESSION:
        DesktopHelper::RestoreSystemTaskbar();
        return TRUE;

    case WM_ENDSESSION:
        if (wParam != FALSE) {
            DesktopHelper::RestoreSystemTaskbar();
        }
        return 0;

    case WM_DISPLAYCHANGE:
        m_graphics.RefreshBlurredWallpaper();
        for (auto& mod : m_modules) {
            mod->OnDisplayChanged();
        }
        RequestFrame();
        return 0;

    default:
        return DefWindowProcW(m_hostHwnd, msg, wParam, lParam);
    }
}

void AppContext::ProcessRenderFrame() {
    m_scheduler.NotifyFrameHandled();

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);

    float dt = 1.0f / 60.0f;
    if (m_hasLastFrameTime && m_qpcFreq.QuadPart > 0) {
        double elapsed = static_cast<double>(now.QuadPart - m_lastFrameTime.QuadPart) /
                         static_cast<double>(m_qpcFreq.QuadPart);
        dt = static_cast<float>(std::clamp(elapsed, 0.001, 0.05));
    }
    m_lastFrameTime = now;
    m_hasLastFrameTime = true;

    bool anyStillAnimating = false;
    for (auto& mod : m_modules) {
        if (mod->OnRenderFrame(dt)) {
            anyStillAnimating = true;
        }
    }

    if (!anyStillAnimating) {
        m_scheduler.StopAnimating();
        m_hasLastFrameTime = false;
    }
}

} // namespace lg
