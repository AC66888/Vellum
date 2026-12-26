#include "core/AppContext.h"
#include "core/AppPaths.h"
#include "core/ClickAuditLog.h"
#include "core/DesktopHelper.h"

#include <psapi.h>
#include <shlobj.h>
#include <wtsapi32.h>
#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <fstream>

namespace lg {

namespace {
constexpr wchar_t kHostClassName[] = L"LiquidGlassHostWindow";
constexpr int kHotKeyLauncher = 9001;
constexpr int kHotKeyDock = 9002;
constexpr int kHotKeyGlassTuner = 9003;

std::wstring QueryExeNameLowerByHwnd(HWND hwnd) {
    if (!hwnd) return {};
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) return {};
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) return {};
    wchar_t path[MAX_PATH]{};
    DWORD sz = MAX_PATH;
    std::wstring out;
    if (QueryFullProcessImageNameW(hp, 0, path, &sz)) {
        out = std::filesystem::path(path).filename().wstring();
        std::transform(out.begin(), out.end(), out.begin(), [](wchar_t c) {
            return static_cast<wchar_t>(std::towlower(c));
        });
    }
    CloseHandle(hp);
    return out;
}
} // namespace

void AppContext::LogStartupMilestone(const char* stage) {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    double ms = 0.0;
    if (m_qpcFreq.QuadPart > 0 && m_startupQpc.QuadPart > 0) {
        ms = static_cast<double>(now.QuadPart - m_startupQpc.QuadPart) * 1000.0 /
             static_cast<double>(m_qpcFreq.QuadPart);
    }
    char line[192]{};
    std::snprintf(line, sizeof(line), "[Vellum Startup] %-28s : %6.2f ms\n", stage ? stage : "", ms);
    OutputDebugStringA(line);

    if (!ClickAuditLog::Instance().IsEnabled()) {
        return;
    }
    const auto dir = AppPaths::GetLogDir();
    std::ofstream ofs(dir / L"startup_perf.log", std::ios::app);
    if (ofs.is_open()) {
        ofs << line;
    }
}

void AppContext::MarkExeFlashing(const std::wstring& exeLower) {
    if (exeLower.empty()) return;
    const bool inserted = m_flashingExes.insert(exeLower).second;
    if (inserted || !m_flashStartMs.contains(exeLower)) {
        m_flashStartMs[exeLower] = GetTickCount64();
    }
    RequestFrame();
}

void AppContext::ClearExeFlashing(const std::wstring& exeLower) {
    if (exeLower.empty()) return;
    if (m_flashingExes.erase(exeLower) > 0) {
        m_flashStartMs.erase(exeLower);
        RequestFrame();
    }
}

void AppContext::MarkHwndFlashing(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    if (hwnd == GetForegroundWindow()) return;
    const std::wstring exe = QueryExeNameLowerByHwnd(hwnd);
    if (!exe.empty()) {
        MarkExeFlashing(exe);
    }
}

void AppContext::ClearHwndFlashing(HWND hwnd) {
    if (!hwnd) return;
    const std::wstring exe = QueryExeNameLowerByHwnd(hwnd);
    if (!exe.empty()) {
        ClearExeFlashing(exe);
    }
}

bool AppContext::IsExeFlashing(const std::wstring& exeName) const {
    if (exeName.empty()) return false;
    std::wstring low = exeName;
    std::transform(low.begin(), low.end(), low.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return m_flashingExes.contains(low);
}

ULONGLONG AppContext::FlashStartMs(const std::wstring& exeName) const {
    if (exeName.empty()) return 0;
    std::wstring low = exeName;
    std::transform(low.begin(), low.end(), low.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    auto it = m_flashStartMs.find(low);
    return (it != m_flashStartMs.end()) ? it->second : 0;
}

void AppContext::RegisterShellWindowListener(void* token, std::function<void(UINT event, HWND hwnd)> cb) {
    UnregisterShellWindowListener(token);
    if (token && cb) {
        m_shellWindowListeners.emplace_back(token, std::move(cb));
    }
}

void AppContext::UnregisterShellWindowListener(void* token) {
    m_shellWindowListeners.erase(
        std::remove_if(m_shellWindowListeners.begin(), m_shellWindowListeners.end(),
                       [token](const auto& p) { return p.first == token; }),
        m_shellWindowListeners.end());
}

AppContext::~AppContext() {
    Shutdown();
}

bool AppContext::Initialize(HINSTANCE hInstance) {
    m_hInstance = hInstance;
    QueryPerformanceFrequency(&m_qpcFreq);
    QueryPerformanceCounter(&m_startupQpc);
    LogStartupMilestone("Initialize_start");

    m_config.Load();
    DesktopHelper::InstallTaskbarSafetyHooks();
    DesktopHelper::SetWorkAreaReserveDip(m_config.Config().reserveBarWorkArea ? 68 : 0);
    DesktopHelper::SetHideSecondaryTaskbars(m_config.Config().hideSecondaryTaskbars);
    WindowPreviewPopup::SetNcmCdpSyncEnabled(m_config.Config().enableNcmCdpSync);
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

    m_media.Initialize(
        m_graphics,
        m_hostHwnd,
        m_config.Config().onlineLyricsEnabled,
        m_config.Config().enableNcmCdpSync);
    m_preview.Initialize(*this);
    m_wtsRegistered = WTSRegisterSessionNotification(m_hostHwnd, NOTIFY_FOR_THIS_SESSION) != FALSE;
    m_powerNotify = RegisterPowerSettingNotification(m_hostHwnd, &GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_WINDOW_HANDLE);
    m_msgShellHook = RegisterWindowMessageW(L"SHELLHOOK");
    m_shellHookRegistered = RegisterShellHookWindow(m_hostHwnd) != FALSE;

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
    monCb.onScreenshotOverlayChanged = [this](HWND screenshotHwnd) {
        m_activeScreenshotOverlay = screenshotHwnd;
        for (const auto& [owner, fn] : m_screenshotYieldHandlers) {
            if (fn) fn(screenshotHwnd);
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
        if (fgHwnd && IsWindow(fgHwnd)) {
            DWORD pid = 0;
            GetWindowThreadProcessId(fgHwnd, &pid);
            if (pid != 0 && pid != GetCurrentProcessId()) {
                wchar_t cls[64]{};
                GetClassNameW(fgHwnd, cls, ARRAYSIZE(cls));
                if (wcscmp(cls, L"Shell_TrayWnd") != 0 &&
                    wcscmp(cls, L"Shell_SecondaryTrayWnd") != 0 &&
                    wcscmp(cls, L"Progman") != 0 &&
                    wcscmp(cls, L"WorkerW") != 0) {
                    m_lastExternalForegroundHwnd = fgHwnd;
                }
            }
            ClearHwndFlashing(fgHwnd);
        }
    };
    monCb.onWinKeyTap = [this]() -> bool {
        if (!m_config.Config().winKeyLucentFirst) {
            return false;
        }
        // 已打开琉光统一菜单时再按 Win：关闭琉光菜单并放行给原生 Windows 开始菜单（Lucent first, Windows second）
        if (IsLauncherOpen()) {
            if (m_hostHwnd) {
                PostMessageW(m_hostHwnd, kMsgWinKeyTap, 1, 0);
            }
            return false;
        }
        if (m_hostHwnd) {
            PostMessageW(m_hostHwnd, kMsgWinKeyTap, 0, 0);
        }
        return true;
    };
    m_monitor.Initialize(std::move(monCb));

    TrayIcon::Callbacks trayCb;
    trayCb.onOpenSettings = [this]() { ToggleSettings(); };
    trayCb.onOpenControlCenter = [this]() { ToggleControlCenter(); };
    trayCb.onOpenLauncher = [this]() { ToggleLauncher(); };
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

    // 隐藏系统任务栏放到最后异步执行。ShowWindow 作用于 Shell_TrayWnd 时会同步等
    // explorer 应答，而此时 TaskbarTap 的视觉树回调正挂在同一个 explorer 上，
    // 两边互等会让进程停在初始化早期（实测内存卡在 10.6MB 不动）。
    if (m_config.Config().hideSystemTaskbar) {
        PostMessageW(m_hostHwnd, kMsgDeferredHideTaskbar, 0, 0);
    }

    // 注册可配置的全局热键并记录冲突状态
    RebindHotKeys();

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
    m_preview.Shutdown();
    m_media.Shutdown();
    m_graphics.Shutdown();

    if (m_powerNotify) {
        UnregisterPowerSettingNotification(m_powerNotify);
        m_powerNotify = nullptr;
    }
    if (m_hostHwnd) {
        if (m_shellHookRegistered) {
            DeregisterShellHookWindow(m_hostHwnd);
            m_shellHookRegistered = false;
        }
        if (m_wtsRegistered) {
            WTSUnRegisterSessionNotification(m_hostHwnd);
            m_wtsRegistered = false;
        }
        UnregisterHotKey(m_hostHwnd, kHotKeyLauncher);
        UnregisterHotKey(m_hostHwnd, kHotKeyDock);
        UnregisterHotKey(m_hostHwnd, kHotKeyGlassTuner);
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

void AppContext::SetDockSummonHandler(std::function<void()> onToggleDock) {
    m_onToggleDock = std::move(onToggleDock);
}

void AppContext::SetDockEnabledHandler(std::function<void(bool)> onSetDockEnabled) {
    m_onSetDockEnabled = std::move(onSetDockEnabled);
}

void AppContext::SetLauncherStateHandlers(std::function<bool()> isOpen, std::function<void()> closeNow) {
    m_isLauncherOpen = std::move(isOpen);
    m_closeLauncherNow = std::move(closeNow);
}

bool AppContext::IsLauncherOpen() const {
    return m_isLauncherOpen ? m_isLauncherOpen() : false;
}

ThemePalette AppContext::CurrentThemePalette() const {
    return GetThemePalette(m_config.Config().themePreset);
}

void AppContext::SetThemePreset(const std::string& preset) {
    if (m_config.Config().themePreset == preset) {
        return;
    }
    m_config.Config().themePreset = preset;
    m_config.Save();
    const ThemePalette pal = CurrentThemePalette();
    for (auto& mod : m_modules) {
        mod->OnThemeChanged(pal.isLight);
    }
    RequestFrame();
}

void AppContext::SetUnifiedBarMode(bool enabled) {
    if (m_config.Config().unifiedBarMode == enabled) {
        return;
    }
    m_config.Config().unifiedBarMode = enabled;
    m_config.Save();
    for (auto& mod : m_modules) {
        mod->OnDisplayChanged();
    }
    RequestFrame();
}

void AppContext::SetBulgeEffect(bool enabled) {
    if (m_config.Config().bulgeEffect == enabled) {
        return;
    }
    m_config.Config().bulgeEffect = enabled;
    m_config.Save();
    RequestFrame();
}

void AppContext::SetExcludeFromCapture(bool excluded) {
    if (m_config.Config().excludeFromCapture == excluded) {
        return;
    }
    m_config.Config().excludeFromCapture = excluded;
    m_config.Save();
    for (auto& mod : m_modules) {
        mod->OnDisplayChanged();
    }
    RequestFrame();
}

void AppContext::SetWinKeyLucentFirst(bool enabled) {
    if (m_config.Config().winKeyLucentFirst == enabled) {
        return;
    }
    m_config.Config().winKeyLucentFirst = enabled;
    m_config.Save();
}

void AppContext::SetReserveBarWorkArea(bool enabled) {
    if (m_config.Config().reserveBarWorkArea == enabled) {
        return;
    }
    m_config.Config().reserveBarWorkArea = enabled;
    m_config.Save();
    DesktopHelper::SetWorkAreaReserveDip(enabled ? 68 : 0);
    for (auto& mod : m_modules) {
        mod->OnDisplayChanged();
    }
    RequestFrame();
}

void AppContext::SetHideSecondaryTaskbars(bool enabled) {
    if (m_config.Config().hideSecondaryTaskbars == enabled) {
        return;
    }
    m_config.Config().hideSecondaryTaskbars = enabled;
    m_config.Save();
    DesktopHelper::SetHideSecondaryTaskbars(enabled);
}

void AppContext::SetNcmCdpSyncEnabled(bool enabled) {
    if (m_config.Config().enableNcmCdpSync == enabled) {
        return;
    }
    m_config.Config().enableNcmCdpSync = enabled;
    m_config.Save();
    WindowPreviewPopup::SetNcmCdpSyncEnabled(enabled);
    m_media.SetNcmCdpSyncEnabled(enabled);
}

void AppContext::SetHotkeyPreset(int slot, const std::string& preset) {
    if (slot == 0) {
        m_config.Config().hotkeyLauncher = preset;
    } else if (slot == 1) {
        m_config.Config().hotkeyDock = preset;
    } else if (slot == 2) {
        m_config.Config().hotkeyGlassTuner = preset;
    } else {
        return;
    }
    m_config.Save();
    RebindHotKeys();
}

int AppContext::HotkeyStatus(int slot) const {
    if (slot < 0 || slot >= 3) {
        return 0;
    }
    return m_hotkeyStatus[slot];
}

void AppContext::RebindHotKeys() {
    if (!m_hostHwnd) {
        return;
    }
    UnregisterHotKey(m_hostHwnd, kHotKeyLauncher);
    UnregisterHotKey(m_hostHwnd, kHotKeyDock);
    UnregisterHotKey(m_hostHwnd, kHotKeyGlassTuner);

    auto bindOne = [this](int slot, int id, const std::string& preset) {
        if (preset.empty() || preset == "off") {
            m_hotkeyStatus[slot] = 0;
            return;
        }
        UINT mods = MOD_NOREPEAT;
        UINT vk = 0;
        if (preset == "alt+space") {
            mods |= MOD_ALT;
            vk = VK_SPACE;
        } else if (preset == "ctrl+space") {
            mods |= MOD_CONTROL;
            vk = VK_SPACE;
        } else if (preset == "win+shift+space") {
            mods |= MOD_WIN | MOD_SHIFT;
            vk = VK_SPACE;
        } else if (preset == "win+insert") {
            mods |= MOD_WIN;
            vk = VK_INSERT;
        } else if (preset == "alt+d") {
            mods |= MOD_ALT;
            vk = 'D';
        } else if (preset == "ctrl+shift+g") {
            mods |= MOD_CONTROL | MOD_SHIFT;
            vk = 'G';
        } else {
            m_hotkeyStatus[slot] = 0;
            return;
        }
        const BOOL ok = RegisterHotKey(m_hostHwnd, id, mods, vk);
        m_hotkeyStatus[slot] = ok ? 1 : 2;
        if (!ok) {
            ClickAuditLog::Instance().Log("HOTKEY", "RegisterHotKey conflict slot=%d preset=%s err=%lu",
                                          slot, preset.c_str(), static_cast<unsigned long>(GetLastError()));
        }
    };

    const auto& cfg = m_config.Config();
    bindOne(0, kHotKeyLauncher, cfg.hotkeyLauncher);
    bindOne(1, kHotKeyDock, cfg.hotkeyDock);
    bindOne(2, kHotKeyGlassTuner, cfg.hotkeyGlassTuner);
}

void AppContext::ApplyCaptureAffinity(HWND hwnd) const {
    if (!hwnd || !IsWindow(hwnd)) {
        return;
    }
    const DWORD aff = m_config.Config().excludeFromCapture ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE;
    SetWindowDisplayAffinity(hwnd, aff);
}

void AppContext::SetGlassTunerHandler(std::function<void()> onToggleGlassTuner) {
    m_onToggleGlassTuner = std::move(onToggleGlassTuner);
}

void AppContext::SetDockExternalDragHandlers(
    std::function<bool(POINT screenPt)> onDragMove,
    std::function<void()> onDragLeave,
    std::function<bool(const std::wstring& path, const std::wstring& name, const std::wstring& aumid, bool isUwp, POINT screenPt)> onDragDrop) {
    m_onDockExtDragMove = std::move(onDragMove);
    m_onDockExtDragLeave = std::move(onDragLeave);
    m_onDockExtDragDrop = std::move(onDragDrop);
}

bool AppContext::NotifyDockExternalDragMove(POINT screenPt) {
    return m_onDockExtDragMove ? m_onDockExtDragMove(screenPt) : false;
}

void AppContext::NotifyDockExternalDragLeave() {
    if (m_onDockExtDragLeave) {
        m_onDockExtDragLeave();
    }
}

bool AppContext::NotifyDockExternalDragDrop(
    const std::wstring& path,
    const std::wstring& name,
    const std::wstring& aumid,
    bool isUwp,
    POINT screenPt) {
    return m_onDockExtDragDrop ? m_onDockExtDragDrop(path, name, aumid, isUwp, screenPt) : false;
}

void AppContext::RegisterTransientPopupCloser(void* owner, std::function<void()> closer) {
    UnregisterTransientPopupCloser(owner);
    m_transientClosers.emplace_back(owner, std::move(closer));
}

void AppContext::UnregisterTransientPopupCloser(void* owner) {
    m_transientClosers.erase(
        std::remove_if(m_transientClosers.begin(), m_transientClosers.end(),
                       [owner](const auto& kv) { return kv.first == owner; }),
        m_transientClosers.end());
}

void AppContext::NotifyTransientPopupOpened(void* owner) {
    auto copy = m_transientClosers;
    for (const auto& [k, fn] : copy) {
        if (k != owner && fn) {
            fn();
        }
    }
}

void AppContext::RegisterScreenshotYieldHandler(void* owner, std::function<void(HWND)> handler) {
    UnregisterScreenshotYieldHandler(owner);
    m_screenshotYieldHandlers.emplace_back(owner, std::move(handler));
}

void AppContext::UnregisterScreenshotYieldHandler(void* owner) {
    m_screenshotYieldHandlers.erase(
        std::remove_if(m_screenshotYieldHandlers.begin(), m_screenshotYieldHandlers.end(),
                       [owner](const auto& kv) { return kv.first == owner; }),
        m_screenshotYieldHandlers.end());
}

void AppContext::ToggleDock() {
    if (m_onToggleDock) {
        m_onToggleDock();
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
    m_preview.OnDeviceLost();
    m_media.OnDeviceLost();
    if (m_graphics.Recreate()) {
        m_media.OnDeviceRestored();
        m_preview.OnDeviceRestored();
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

    case kMsgDeferredHideTaskbar:
        // 后台线程异步隐藏系统任务栏并调整工作区，主 UI 线程 0ms 返回，彻底杜绝启动卡死
        DesktopHelper::HideSystemTaskbarAsync(m_hostHwnd, kMsgDeferredHideTaskbarDone);
        return 0;

    case kMsgDeferredHideTaskbarDone:
        DesktopHelper::EnsureTaskbarHookInstalled();
        for (auto& mod : m_modules) {
            mod->OnDisplayChanged();
        }
        RequestFrame();
        return 0;

    case kMsgWinKeyTap:
        if (wParam == 1) {
            if (m_closeLauncherNow) {
                m_closeLauncherNow();
            }
        } else {
            ToggleLauncher();
        }
        return 0;

    case WM_WTSSESSION_CHANGE:
        return 0;

    case WM_POWERBROADCAST:
        return TRUE;

    case WM_HOTKEY:
        if (static_cast<int>(wParam) == kHotKeyLauncher) {
            ToggleLauncher();
        } else if (static_cast<int>(wParam) == kHotKeyDock) {
            ToggleDock();
        } else if (static_cast<int>(wParam) == kHotKeyGlassTuner && m_onToggleGlassTuner) {
            m_onToggleGlassTuner();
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
        // 任务栏高度/位置变化、自动隐藏开关、任务栏移到别的屏幕边界时，
        // 工作区会变。不重算就会出现 Dock 被任务栏盖住、贴边悬空或干脆看不见。
        if (wParam == SPI_SETWORKAREA) {
            for (auto& mod : m_modules) {
                mod->OnDisplayChanged();
            }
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
        DesktopHelper::SyncWorkAreaForHiddenTaskbar();
        m_graphics.RefreshBlurredWallpaper();
        for (auto& mod : m_modules) {
            mod->OnDisplayChanged();
        }
        RequestFrame();
        return 0;

    default:
        if (m_msgShellHook != 0 && msg == m_msgShellHook) {
            const UINT ev = static_cast<UINT>(wParam);
            HWND target = reinterpret_cast<HWND>(lParam);
            // HSHELL_FLASH (0x8006) / HSHELL_REDRAW | 0x8000 -> 后台窗口新消息闪烁提醒
            if (ev == HSHELL_FLASH || ev == (HSHELL_REDRAW | 0x8000)) {
                MarkHwndFlashing(target);
            } else if (ev == HSHELL_WINDOWACTIVATED || ev == HSHELL_RUDEAPPACTIVATED) {
                ClearHwndFlashing(target);
            }
            if (ev == HSHELL_WINDOWDESTROYED) {
                m_preview.OnTargetWindowMinimizedOrDestroyed(target);
            }
            if (ev == HSHELL_WINDOWCREATED || ev == HSHELL_WINDOWDESTROYED ||
                ev == HSHELL_WINDOWACTIVATED || ev == HSHELL_RUDEAPPACTIVATED ||
                ev == HSHELL_FLASH || ev == (HSHELL_REDRAW | 0x8000)) {
                auto listeners = m_shellWindowListeners;
                for (const auto& [tok, cb] : listeners) {
                    if (cb) cb(ev, target);
                }
            }
            return 0;
        }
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
        const ULONGLONG t0 = GetTickCount64();
        if (mod->OnRenderFrame(dt)) {
            anyStillAnimating = true;
        }
        const ULONGLONG modMs = GetTickCount64() - t0;
        if (modMs >= 30) {
            const std::wstring modName(mod->Name());
            ClickAuditLog::Instance().Log("SLOW_MOD", "mod=%ls costMs=%llu", modName.c_str(), modMs);
        }
    }

    if (!anyStillAnimating) {
        m_scheduler.StopAnimating();
        m_hasLastFrameTime = false;
    }
}

} // namespace lg
