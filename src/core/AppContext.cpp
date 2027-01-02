#include "core/AppContext.h"
#include "core/AppPaths.h"
#include "core/ClickAuditLog.h"
#include "core/DesktopHelper.h"
#include "core/HotkeyUtils.h"

#include <psapi.h>
#include <shlobj.h>
#include <wtsapi32.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace lg {

namespace {
constexpr wchar_t kHostClassName[] = L"VellumHostWindow";
constexpr int kHotKeyBaseId = 9001;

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

bool AppContext::ParseHotkeySpec(const std::string& spec, UINT& outMods, UINT& outVk) {
    return lg::ParseHotkeySpec(spec, outMods, outVk);
}

std::wstring AppContext::FormatHotkeyLabel(const std::string& spec) {
    return lg::FormatHotkeyLabel(spec);
}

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
    const bool needWorkArea = m_config.Config().reserveBarWorkArea &&
                              m_config.Config().statusBarEnabled &&
                              m_config.Config().statusBarAutoHide == 0;
    DesktopHelper::SetWorkAreaReserveDip(needWorkArea ? 68 : 0);
    DesktopHelper::SetHideSecondaryTaskbars(m_config.Config().hideSecondaryTaskbars);
    WindowPreviewPopup::SetNcmCdpSyncEnabled(m_config.Config().enableNcmCdpSync);

    // 同步开机自启状态，并在便携目录移动后自动更新指向当前 exePath
    if (m_config.Config().autoStart != DesktopHelper::IsAutoStartEnabled()) {
        DesktopHelper::SetAutoStartEnabled(m_config.Config().autoStart);
    } else if (m_config.Config().autoStart) {
        DesktopHelper::SyncAutoStartExecutablePath();
    }
    m_isLightTheme = CurrentThemePalette().isLight;
    UpdateBatteryState();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &AppContext::HostWndProc;
    wc.hInstance = m_hInstance;
    wc.lpszClassName = kHostClassName;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    m_hostHwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kHostClassName,
        L"VellumHost",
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
    m_media.SetLyricsWhitelistBrowsers(m_config.Config().lyricsWhitelistBrowsers);
    m_media.SetLyricsShowTranslation(m_config.Config().lyricsShowTranslation);
    m_media.SetLyricsOffsetMs(m_config.Config().lyricsOffsetMs);

    // 全局单一共享硬件控制器：彻底消灭多模块各自实例化音频/亮度导致的数值脱节
    m_audio.Initialize(m_hostHwnd, kMsgAudioNotify);
    m_brightness.Initialize(m_hostHwnd, kMsgBrightnessNotify);

    m_preview.Initialize(*this);
    m_wtsRegistered = WTSRegisterSessionNotification(m_hostHwnd, NOTIFY_FOR_THIS_SESSION) != FALSE;
    m_powerNotify = RegisterPowerSettingNotification(m_hostHwnd, &GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_WINDOW_HANDLE);
    m_msgShellHook = RegisterWindowMessageW(L"SHELLHOOK");
    m_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    m_shellHookRegistered = RegisterShellHookWindow(m_hostHwnd) != FALSE;

    if (!m_scheduler.Initialize(m_hostHwnd, kRenderFrameMsg)) {
        return false;
    }

    SystemEventMonitor::Callbacks monCb;
    monCb.onFullscreenChanged = [this](bool isFullscreen) {
        m_scheduler.SetSuspended(isFullscreen || IsSessionPaused());
        m_hasLastFrameTime = false;
        for (auto& mod : m_modules) {
            mod->OnFullscreenChanged(isFullscreen);
        }
    };
    monCb.onScreenshotOverlayChanged = [this](HWND screenshotHwnd) {
        m_activeScreenshotOverlay = screenshotHwnd;
        auto handlersCopy = m_screenshotYieldHandlers;
        for (const auto& [owner, fn] : handlersCopy) {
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
    m_monitor.SetWinKeyInterceptWanted(m_config.Config().winKeyLucentFirst);

    TrayIcon::Callbacks trayCb;
    trayCb.launcherHotkeyLabel = [this]() {
        return FormatHotkeyLabel(m_config.Config().hotkeyLauncher);
    };
    trayCb.onOpenSettings = [this]() { ToggleSettings(); };
    trayCb.onOpenControlCenter = [this]() { ToggleControlCenter(); };
    trayCb.onOpenLauncher = [this]() { ToggleLauncher(); };
    trayCb.isDockEnabled = [this]() {
        return m_isDockEnabled ? m_isDockEnabled() : m_config.Config().dockEnabled;
    };
    trayCb.onToggleDock = [this]() {
        if (m_onToggleDockEnabled) m_onToggleDockEnabled();
    };
    trayCb.isStatusBarEnabled = [this]() {
        return m_isStatusBarEnabled ? m_isStatusBarEnabled() : false;
    };
    trayCb.onToggleStatusBar = [this]() {
        if (m_onToggleStatusBar) m_onToggleStatusBar();
    };
    trayCb.isClockWidgetEnabled = [this]() {
        return m_isClockWidgetEnabled ? m_isClockWidgetEnabled() : false;
    };
    trayCb.isMusicWidgetEnabled = [this]() {
        return m_isMusicWidgetEnabled ? m_isMusicWidgetEnabled() : false;
    };
    trayCb.isLyricWidgetEnabled = [this]() {
        return m_isLyricWidgetEnabled ? m_isLyricWidgetEnabled() : false;
    };
    trayCb.isSysMonitorWidgetEnabled = [this]() {
        return m_isSysMonitorWidgetEnabled ? m_isSysMonitorWidgetEnabled() : false;
    };
    trayCb.isNoteWidgetEnabled = [this]() {
        return m_isNoteWidgetEnabled ? m_isNoteWidgetEnabled() : false;
    };
    trayCb.onToggleClockWidget = [this]() {
        if (m_onToggleClockWidget) m_onToggleClockWidget();
    };
    trayCb.onToggleMusicWidget = [this]() {
        if (m_onToggleMusicWidget) m_onToggleMusicWidget();
    };
    trayCb.onToggleLyricWidget = [this]() {
        if (m_onToggleLyricWidget) m_onToggleLyricWidget();
    };
    trayCb.onToggleSysMonitorWidget = [this]() {
        if (m_onToggleSysMonitorWidget) m_onToggleSysMonitorWidget();
    };
    trayCb.onToggleNoteWidget = [this]() {
        if (m_onToggleNoteWidget) m_onToggleNoteWidget();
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

    if (m_config.Config().hideSystemTaskbar) {
        PostMessageW(m_hostHwnd, kMsgDeferredHideTaskbar, 0, 0);
    }

    RebindHotKeys();
    // 独立轻保活（仅在已有媒体会话且未暂停时每 3s 校准 SMTC，不依赖 MusicWidget 存活）
    SetTimer(m_hostHwnd, kTimerMediaKeepAlive, 3000, nullptr);
    return true;
}

void AppContext::Shutdown() {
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
    m_brightness.Shutdown();
    m_audio.Shutdown();
    m_media.Shutdown();
    m_graphics.Shutdown();

    if (m_powerNotify) {
        UnregisterPowerSettingNotification(m_powerNotify);
        m_powerNotify = nullptr;
    }
    if (m_hostHwnd) {
        KillTimer(m_hostHwnd, kTimerDeviceRetry);
        KillTimer(m_hostHwnd, kTimerMediaKeepAlive);
        if (m_shellHookRegistered) {
            DeregisterShellHookWindow(m_hostHwnd);
            m_shellHookRegistered = false;
        }
        if (m_wtsRegistered) {
            WTSUnRegisterSessionNotification(m_hostHwnd);
            m_wtsRegistered = false;
        }
        for (int i = 0; i < kHotkeySlotCount; ++i) {
            UnregisterHotKey(m_hostHwnd, kHotKeyBaseId + i);
        }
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
    std::function<void()> onToggleMusic,
    std::function<bool()> isLyricEnabled,
    std::function<void()> onToggleLyric,
    std::function<bool()> isSysMonEnabled,
    std::function<void()> onToggleSysMon,
    std::function<bool()> isNoteEnabled,
    std::function<void()> onToggleNote) {
    m_isClockWidgetEnabled = std::move(isClockEnabled);
    m_isMusicWidgetEnabled = std::move(isMusicEnabled);
    m_onToggleClockWidget = std::move(onToggleClock);
    m_onToggleMusicWidget = std::move(onToggleMusic);
    m_isLyricWidgetEnabled = std::move(isLyricEnabled);
    m_onToggleLyricWidget = std::move(onToggleLyric);
    m_isSysMonitorWidgetEnabled = std::move(isSysMonEnabled);
    m_onToggleSysMonitorWidget = std::move(onToggleSysMon);
    m_isNoteWidgetEnabled = std::move(isNoteEnabled);
    m_onToggleNoteWidget = std::move(onToggleNote);
}

void AppContext::SetStatusBarTrayHandlers(
    std::function<bool()> isStatusBarEnabled,
    std::function<void()> onToggleStatusBar) {
    m_isStatusBarEnabled = std::move(isStatusBarEnabled);
    m_onToggleStatusBar = std::move(onToggleStatusBar);
}

void AppContext::SetDockTrayHandlers(
    std::function<bool()> isDockEnabled,
    std::function<void()> onToggleDockEnabled) {
    m_isDockEnabled = std::move(isDockEnabled);
    m_onToggleDockEnabled = std::move(onToggleDockEnabled);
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
    if (m_onToggleControlCenter) m_onToggleControlCenter();
}

void AppContext::ToggleLauncher() {
    if (m_onToggleLauncher) m_onToggleLauncher();
}

void AppContext::ToggleSettings() {
    if (m_onToggleSettings) m_onToggleSettings();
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

void AppContext::SetGlassTunerHandlers(
    std::function<void()> onToggleGlassTuner,
    std::function<void()> onDisplayChanged,
    std::function<void()> onDeviceLost) {
    m_onToggleGlassTuner = std::move(onToggleGlassTuner);
    m_onGlassTunerDisplayChanged = std::move(onDisplayChanged);
    m_onGlassTunerDeviceLost = std::move(onDeviceLost);
}

void AppContext::SetGlassTunerHandler(std::function<void()> onToggleGlassTuner) {
    m_onToggleGlassTuner = std::move(onToggleGlassTuner);
}

void AppContext::SetLyricsHotkeyHandlers(
    std::function<void()> onToggleLyrics,
    std::function<void(int deltaMs)> onAdjustOffset) {
    m_onToggleLyricsHotkey = std::move(onToggleLyrics);
    m_onAdjustLyricsOffset = std::move(onAdjustOffset);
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
    m_isLightTheme = pal.isLight;
    for (auto& mod : m_modules) {
        mod->OnThemeChanged(pal.isLight);
        mod->OnThemePresetChanged(preset);
    }
    RequestFrame();
}

void AppContext::SetUnifiedBarMode(bool enabled) {
    if (m_config.Config().unifiedBarMode == enabled) {
        return;
    }
    m_config.Config().unifiedBarMode = enabled;
    m_config.Save();
    NotifyDisplayGeometryChanged();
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
    m_preview.OnDisplayChanged();
    if (m_onGlassTunerDisplayChanged) {
        m_onGlassTunerDisplayChanged();
    }
    NotifyDisplayGeometryChanged();
}

void AppContext::SetWinKeyLucentFirst(bool enabled) {
    if (m_config.Config().winKeyLucentFirst == enabled) {
        return;
    }
    m_config.Config().winKeyLucentFirst = enabled;
    m_config.Save();
    m_monitor.SetWinKeyInterceptWanted(enabled);
}

void AppContext::SetReserveBarWorkArea(bool enabled) {
    if (m_config.Config().reserveBarWorkArea == enabled) {
        return;
    }
    m_config.Config().reserveBarWorkArea = enabled;
    m_config.Save();
    const bool need = enabled && m_config.Config().statusBarEnabled && m_config.Config().statusBarAutoHide == 0;
    DesktopHelper::SetWorkAreaReserveDip(need ? 68 : 0);
    NotifyDisplayGeometryChanged();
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
    auto& cfg = m_config.Config();
    switch (slot) {
    case 0: cfg.hotkeyLauncher = preset; break;
    case 1: cfg.hotkeyDock = preset; break;
    case 2: cfg.hotkeyGlassTuner = preset; break;
    case 3: cfg.hotkeyControlCenter = preset; break;
    case 4: cfg.hotkeySettings = preset; break;
    case 5: cfg.hotkeyLyricsToggle = preset; break;
    case 6: cfg.hotkeyLyricsOffsetMinus = preset; break;
    case 7: cfg.hotkeyLyricsOffsetPlus = preset; break;
    default: return;
    }
    m_config.Save();
    RebindHotKeys();
}

std::string AppContext::HotkeySpec(int slot) const {
    const auto& cfg = m_config.Config();
    switch (slot) {
    case 0: return cfg.hotkeyLauncher;
    case 1: return cfg.hotkeyDock;
    case 2: return cfg.hotkeyGlassTuner;
    case 3: return cfg.hotkeyControlCenter;
    case 4: return cfg.hotkeySettings;
    case 5: return cfg.hotkeyLyricsToggle;
    case 6: return cfg.hotkeyLyricsOffsetMinus;
    case 7: return cfg.hotkeyLyricsOffsetPlus;
    default: return "off";
    }
}

int AppContext::HotkeyStatus(int slot) const {
    if (slot < 0 || slot >= kHotkeySlotCount) {
        return 0;
    }
    return m_hotkeyStatus[static_cast<size_t>(slot)];
}

void AppContext::RebindHotKeys() {
    if (!m_hostHwnd) {
        return;
    }
    for (int i = 0; i < kHotkeySlotCount; ++i) {
        UnregisterHotKey(m_hostHwnd, kHotKeyBaseId + i);
        const std::string spec = HotkeySpec(i);
        UINT mods = 0;
        UINT vk = 0;
        if (!ParseHotkeySpec(spec, mods, vk)) {
            m_hotkeyStatus[static_cast<size_t>(i)] = 0;
            continue;
        }
        const BOOL ok = RegisterHotKey(m_hostHwnd, kHotKeyBaseId + i, mods, vk);
        m_hotkeyStatus[static_cast<size_t>(i)] = ok ? 1 : 2;
        if (!ok) {
            ClickAuditLog::Instance().Log("HOTKEY", "RegisterHotKey conflict slot=%d spec=%s err=%lu",
                                          i, spec.c_str(), static_cast<unsigned long>(GetLastError()));
        }
    }
}

void AppContext::ApplyCaptureAffinity(HWND hwnd) const {
    if (!hwnd || !IsWindow(hwnd)) {
        return;
    }
    const DWORD aff = m_config.Config().excludeFromCapture ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE;
    SetWindowDisplayAffinity(hwnd, aff);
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
    if (m_onDockExtDragLeave) m_onDockExtDragLeave();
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
    if (m_onToggleDock) m_onToggleDock();
}

void AppContext::SetSystemTaskbarHidden(bool hidden) {
    m_config.Config().hideSystemTaskbar = hidden;
    DesktopHelper::SetSystemTaskbarHidden(hidden);
    m_config.Save();
    NotifyDisplayGeometryChanged();
}

void AppContext::ForceRestoreSystemTaskbar() {
    m_config.Config().hideSystemTaskbar = false;
    DesktopHelper::RestoreSystemTaskbar();
    m_config.Save();
    NotifyDisplayGeometryChanged();
}

void AppContext::NotifyDisplayGeometryChanged() {
    for (auto& mod : m_modules) {
        mod->OnDisplayChanged();
    }
    RequestFrame();
}

void AppContext::RequestFrame() {
    m_frameRequestedDuringDispatch = true;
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
    if (m_recoveringDeviceLost) {
        return;
    }
    m_recoveringDeviceLost = true;
    if (m_onGlassTunerDeviceLost) {
        m_onGlassTunerDeviceLost();
    }
    for (auto& mod : m_modules) {
        mod->OnDeviceLost();
    }
    m_icons.Clear();
    m_preview.OnDeviceLost();
    m_media.OnDeviceLost();
    m_deviceRetryCount = 0;
    AttemptDeviceRecreate();
}

void AppContext::AttemptDeviceRecreate() {
    if (m_graphics.Recreate()) {
        if (m_hostHwnd) {
            KillTimer(m_hostHwnd, kTimerDeviceRetry);
        }
        m_media.OnDeviceRestored();
        m_preview.OnDeviceRestored();
        for (auto& mod : m_modules) {
            mod->OnDeviceRestored();
        }
        m_recoveringDeviceLost = false;
        m_deviceRetryCount = 0;
        RequestFrame();
    } else if (m_hostHwnd && m_deviceRetryCount < 6) {
        ++m_deviceRetryCount;
        SetTimer(m_hostHwnd, kTimerDeviceRetry, 500, nullptr);
    } else {
        m_recoveringDeviceLost = false;
    }
}

void AppContext::UpdateBatteryState() {
    SYSTEM_POWER_STATUS sps{};
    if (GetSystemPowerStatus(&sps)) {
        m_onBattery = (sps.ACLineStatus == 0) || (sps.SystemStatusFlag != 0);
    }
}

void AppContext::BroadcastSessionPowerState() {
    const bool paused = IsSessionPaused();
    m_scheduler.SetSuspended(paused || m_monitor.IsFullscreen());
    for (auto& mod : m_modules) {
        mod->OnSessionPowerChanged(paused, m_onBattery);
    }
    if (!paused && !m_monitor.IsFullscreen()) {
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

    case kMsgAudioNotify:
        m_audio.HandleHostNotify(wParam);
        return 0;

    case kMsgBrightnessNotify:
        m_brightness.HandleHostNotify();
        return 0;

    case kMsgDeferredHideTaskbar:
        DesktopHelper::HideSystemTaskbarAsync(m_hostHwnd, kMsgDeferredHideTaskbarDone);
        return 0;

    case kMsgDeferredHideTaskbarDone:
        DesktopHelper::EnsureTaskbarHookInstalled();
        NotifyDisplayGeometryChanged();
        return 0;

    case kMsgWinKeyTap:
        if (wParam == 1) {
            if (m_closeLauncherNow) m_closeLauncherNow();
        } else {
            ToggleLauncher();
        }
        return 0;

    case WM_TIMER:
        if (wParam == kTimerDeviceRetry) {
            KillTimer(m_hostHwnd, kTimerDeviceRetry);
            AttemptDeviceRecreate();
            return 0;
        }
        if (wParam == kTimerMediaKeepAlive) {
            if (!IsSessionPaused() && !m_monitor.IsFullscreen() && m_media.State().hasSession) {
                m_media.PollSessionState();
            }
            return 0;
        }
        return 0;

    case WM_WTSSESSION_CHANGE:
        if (wParam == WTS_SESSION_LOCK) {
            m_sessionLocked = true;
            BroadcastSessionPowerState();
        } else if (wParam == WTS_SESSION_UNLOCK) {
            m_sessionLocked = false;
            if (m_config.Config().hideSystemTaskbar) {
                DesktopHelper::SyncWorkAreaForHiddenTaskbar();
            }
            BroadcastSessionPowerState();
        }
        return 0;

    case WM_POWERBROADCAST:
        if (wParam == PBT_POWERSETTINGCHANGE && lParam != 0) {
            const auto* setting = reinterpret_cast<const POWERBROADCAST_SETTING*>(lParam);
            if (setting->PowerSetting == GUID_CONSOLE_DISPLAY_STATE && setting->DataLength >= sizeof(DWORD)) {
                const DWORD st = *reinterpret_cast<const DWORD*>(setting->Data);
                m_displayOff = (st == 0);
                BroadcastSessionPowerState();
            }
        } else if (wParam == PBT_APMPOWERSTATUSCHANGE) {
            UpdateBatteryState();
            BroadcastSessionPowerState();
        } else if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
            m_displayOff = false;
            UpdateBatteryState();
            m_brightness.RefreshDisplaysAsync();
            if (m_config.Config().hideSystemTaskbar) {
                DesktopHelper::OnExplorerRestarted();
            }
            BroadcastSessionPowerState();
        }
        return TRUE;

    case WM_HOTKEY: {
        const int slot = static_cast<int>(wParam) - kHotKeyBaseId;
        switch (slot) {
        case 0: ToggleLauncher(); break;
        case 1: ToggleDock(); break;
        case 2: if (m_onToggleGlassTuner) m_onToggleGlassTuner(); break;
        case 3: ToggleControlCenter(); break;
        case 4: ToggleSettings(); break;
        case 5: if (m_onToggleLyricsHotkey) m_onToggleLyricsHotkey(); break;
        case 6: if (m_onAdjustLyricsOffset) m_onAdjustLyricsOffset(-200); break;
        case 7: if (m_onAdjustLyricsOffset) m_onAdjustLyricsOffset(200); break;
        default: break;
        }
        return 0;
    }

    case kRenderFrameMsg:
        ProcessRenderFrame();
        return 0;

    case WM_SETTINGCHANGE: {
        if (wParam == SPI_SETDESKWALLPAPER) {
            m_graphics.RefreshBlurredWallpaper();
            RequestFrame();
        }
        if (wParam == SPI_SETWORKAREA) {
            NotifyDisplayGeometryChanged();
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
        DesktopHelper::SyncSecondaryTaskbarsOnDisplayChange();
        DesktopHelper::SyncWorkAreaForHiddenTaskbar();
        m_brightness.RefreshDisplaysAsync();
        m_graphics.RefreshBlurredWallpaper();
        m_preview.OnDisplayChanged();
        if (m_onGlassTunerDisplayChanged) {
            m_onGlassTunerDisplayChanged();
        }
        NotifyDisplayGeometryChanged();
        return 0;

    default:
        // Explorer 重启自愈：恢复托盘图标、重注册 ShellHook、重绑隐藏任务栏钩子并通知所有模块
        if (m_msgTaskbarCreated != 0 && msg == m_msgTaskbarCreated) {
            m_tray.RestoreAfterExplorerRestart();
            if (m_shellHookRegistered) {
                DeregisterShellHookWindow(m_hostHwnd);
            }
            m_shellHookRegistered = RegisterShellHookWindow(m_hostHwnd) != FALSE;
            DesktopHelper::OnExplorerRestarted();
            for (auto& mod : m_modules) {
                mod->OnExplorerRestarted();
            }
            RequestFrame();
            return 0;
        }
        if (m_msgShellHook != 0 && msg == m_msgShellHook) {
            const UINT ev = static_cast<UINT>(wParam);
            HWND target = reinterpret_cast<HWND>(lParam);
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
    m_frameRequestedDuringDispatch = false;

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

    if (!anyStillAnimating && !m_frameRequestedDuringDispatch) {
        m_scheduler.StopAnimating();
        m_hasLastFrameTime = false;
    }
}

} // namespace lg
