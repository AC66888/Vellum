#pragma once

#include <windows.h>
#include <shellapi.h>
#include <functional>
#include <string>

namespace lg {

class TrayIcon {
public:
    struct Callbacks {
        std::function<void()> onOpenSettings;
        std::function<void()> onOpenControlCenter;
        std::function<void()> onOpenLauncher;
        std::function<std::wstring()> launcherHotkeyLabel;
        std::function<bool()> isDockEnabled;
        std::function<void()> onToggleDock;
        std::function<bool()> isStatusBarEnabled;
        std::function<void()> onToggleStatusBar;
        std::function<bool()> isClockWidgetEnabled;
        std::function<bool()> isMusicWidgetEnabled;
        std::function<bool()> isLyricWidgetEnabled;
        std::function<bool()> isSysMonitorWidgetEnabled;
        std::function<bool()> isNoteWidgetEnabled;
        std::function<void()> onToggleClockWidget;
        std::function<void()> onToggleMusicWidget;
        std::function<void()> onToggleLyricWidget;
        std::function<void()> onToggleSysMonitorWidget;
        std::function<void()> onToggleNoteWidget;
        std::function<void()> onToggleDesktopIcons;
        std::function<bool()> isTaskbarHidden;
        std::function<void()> onToggleTaskbarHidden;
        std::function<void()> onForceRestoreTaskbar;
        std::function<void()> onToggleAutoStart;
        std::function<void()> onExit;
    };

    static constexpr UINT kTrayCallbackMsg = WM_APP + 101;

    TrayIcon() = default;
    ~TrayIcon();

    TrayIcon(const TrayIcon&) = delete;
    TrayIcon& operator=(const TrayIcon&) = delete;

    bool Initialize(HWND hostHwnd, Callbacks callbacks);
    bool RestoreAfterExplorerRestart();
    void Shutdown();
    void HandleMessage(LPARAM lParam);

private:
    static HICON CreateGlassOrbIcon();
    void ShowContextMenu();

    HWND m_hostHwnd = nullptr;
    HICON m_icon = nullptr;
    NOTIFYICONDATAW m_nid{};
    bool m_added = false;
    Callbacks m_callbacks;
};

} // namespace lg
