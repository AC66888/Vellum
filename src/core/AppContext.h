#pragma once

#include <windows.h>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/ConfigManager.h"
#include "core/GraphicsDevice.h"
#include "core/IconCache.h"
#include "core/IModule.h"
#include "core/MediaService.h"
#include "core/SystemEventMonitor.h"
#include "core/ThemePalette.h"
#include "core/TrayIcon.h"
#include "core/VSyncScheduler.h"
#include "core/WindowPreviewPopup.h"

namespace lg {

class AppContext {
public:
    static constexpr UINT kRenderFrameMsg = WM_APP + 102;
    // 延后异步隐藏系统任务栏：避开与 explorer 内 TaskbarTap 视觉树回调的同步等待
    static constexpr UINT kMsgDeferredHideTaskbar = WM_APP + 108;
    static constexpr UINT kMsgDeferredHideTaskbarDone = WM_APP + 109;
    static constexpr UINT kMsgWinKeyTap = WM_APP + 110;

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
    void SetStatusBarTrayHandlers(
        std::function<bool()> isStatusBarEnabled,
        std::function<void()> onToggleStatusBar);
    void SetQuickPanelHandlers(
        std::function<void()> onToggleControlCenter,
        std::function<void()> onToggleLauncher,
        std::function<void()> onToggleSettings);
    void SetDockSummonHandler(std::function<void()> onToggleDock);
    void SetDockEnabledHandler(std::function<void(bool)> onSetDockEnabled);
    void SetLauncherStateHandlers(std::function<bool()> isOpen, std::function<void()> closeNow);
    void SetGlassTunerHandler(std::function<void()> onToggleGlassTuner);

    // Lucent 风格融合主题与全局开关控制
    ThemePalette CurrentThemePalette() const;
    void SetThemePreset(const std::string& preset);
    void SetUnifiedBarMode(bool enabled);
    void SetBulgeEffect(bool enabled);
    void SetExcludeFromCapture(bool excluded);
    void SetWinKeyLucentFirst(bool enabled);
    void SetReserveBarWorkArea(bool enabled);
    void SetHideSecondaryTaskbars(bool enabled);
    void SetNcmCdpSyncEnabled(bool enabled);
    // slot: 0=Launcher, 1=Dock, 2=GlassTuner; status: 0=off, 1=active, 2=conflict
    void SetHotkeyPreset(int slot, const std::string& preset);
    int HotkeyStatus(int slot) const;
    void RebindHotKeys();
    void ApplyCaptureAffinity(HWND hwnd) const;
    bool IsLauncherOpen() const;
    void SetDockExternalDragHandlers(
        std::function<bool(POINT screenPt)> onDragMove,
        std::function<void()> onDragLeave,
        std::function<bool(const std::wstring& path, const std::wstring& name, const std::wstring& aumid, bool isUwp, POINT screenPt)> onDragDrop);
    bool NotifyDockExternalDragMove(POINT screenPt);
    void NotifyDockExternalDragLeave();
    bool NotifyDockExternalDragDrop(const std::wstring& path, const std::wstring& name, const std::wstring& aumid, bool isUwp, POINT screenPt);
    HWND LastExternalForegroundHwnd() const { return m_lastExternalForegroundHwnd; }

    // 全局瞬态浮窗互斥管理器（控制中心 / 托盘浮窗 / Dock预览 / 状态栏预览 / 启动台打开任一即自动关闭其他）
    void RegisterTransientPopupCloser(void* owner, std::function<void()> closer);
    void UnregisterTransientPopupCloser(void* owner);
    void NotifyTransientPopupOpened(void* owner);

    // 截图覆盖窗 Z 序退让（不隐藏 UI，仅让位于截图工具栏下方并暂停 Topmost/底边唤醒）
    HWND ActiveScreenshotOverlay() const { return m_activeScreenshotOverlay; }
    void RegisterScreenshotYieldHandler(void* owner, std::function<void(HWND screenshotHwnd)> handler);
    void UnregisterScreenshotYieldHandler(void* owner);
    void ToggleControlCenter();
    void ToggleLauncher();
    void ToggleSettings();
    void ToggleDock();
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
    VSyncScheduler& Scheduler() { return m_scheduler; }
    WindowPreviewPopup& Preview() { return m_preview; }
    SystemEventMonitor& Monitor() { return m_monitor; }
    void SetDockVisibleTopProvider(std::function<int()> provider) { m_dockVisibleTopProvider = std::move(provider); }
    int VisibleDockTopPx() const { return m_dockVisibleTopProvider ? m_dockVisibleTopProvider() : 0; }
    void SetStatusBarTopProvider(std::function<int()> provider) { m_statusBarTopProvider = std::move(provider); }
    int StatusBarTopPx() const { return m_statusBarTopProvider ? m_statusBarTopProvider() : 0; }
    void LogStartupMilestone(const char* stage);
    void MarkHwndFlashing(HWND hwnd);
    void ClearHwndFlashing(HWND hwnd);
    void MarkExeFlashing(const std::wstring& exeLower);
    void ClearExeFlashing(const std::wstring& exeLower);
    bool IsExeFlashing(const std::wstring& exeLower) const;
    bool HasAnyFlashingApp() const { return !m_flashingExes.empty(); }
    ULONGLONG FlashStartMs(const std::wstring& exeLower) const;

    // 毫秒级 ShellHook 事件分发（HSHELL_WINDOWCREATED / DESTROYED / ACTIVATED / FLASH）
    void RegisterShellWindowListener(void* token, std::function<void(UINT event, HWND hwnd)> cb);
    void UnregisterShellWindowListener(void* token);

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
    SystemEventMonitor m_monitor;
    HPOWERNOTIFY m_powerNotify = nullptr;
    bool m_wtsRegistered = false;
    TrayIcon m_tray;
    VSyncScheduler m_scheduler;
    WindowPreviewPopup m_preview;
    std::function<int()> m_dockVisibleTopProvider;
    std::function<int()> m_statusBarTopProvider;

    std::vector<std::unique_ptr<IModule>> m_modules;
    std::function<bool()> m_isStatusBarEnabled;
    std::function<void()> m_onToggleStatusBar;
    std::function<void()> m_onToggleControlCenter;
    std::function<void()> m_onToggleLauncher;
    std::function<void()> m_onToggleSettings;
    std::function<void()> m_onToggleDock;
    std::function<void(bool)> m_onSetDockEnabled;
    std::function<bool()> m_isLauncherOpen;
    std::function<void()> m_closeLauncherNow;
    std::function<void()> m_onToggleGlassTuner;
    std::function<bool(POINT)> m_onDockExtDragMove;
    std::function<void()> m_onDockExtDragLeave;
    std::function<bool(const std::wstring&, const std::wstring&, const std::wstring&, bool, POINT)> m_onDockExtDragDrop;
    HWND m_lastExternalForegroundHwnd = nullptr;
    HWND m_activeScreenshotOverlay = nullptr;
    std::vector<std::pair<void*, std::function<void()>>> m_transientClosers;
    std::vector<std::pair<void*, std::function<void(HWND)>>> m_screenshotYieldHandlers;
    std::vector<std::pair<void*, std::function<void(UINT, HWND)>>> m_shellWindowListeners;
    std::function<bool()> m_isClockWidgetEnabled;
    std::function<bool()> m_isMusicWidgetEnabled;
    std::function<void()> m_onToggleClockWidget;
    std::function<void()> m_onToggleMusicWidget;
    bool m_isLightTheme = false;
    bool m_shellHookRegistered = false;
    UINT m_msgShellHook = 0;
    int m_hotkeyStatus[3] = { 0, 0, 0 };
    std::unordered_set<std::wstring> m_flashingExes;
    std::unordered_map<std::wstring, ULONGLONG> m_flashStartMs;
    LARGE_INTEGER m_startupQpc{};
    LARGE_INTEGER m_qpcFreq{};
    LARGE_INTEGER m_lastFrameTime{};
    bool m_hasLastFrameTime = false;
};

} // namespace lg
