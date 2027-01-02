#pragma once

#include <windows.h>
#include <string>

namespace lg {

class DesktopHelper {
public:
    static bool AreDesktopIconsVisible();
    static bool ToggleDesktopIcons();

    static bool IsAutoStartEnabled();
    static void SyncAutoStartExecutablePath();
    static bool SetAutoStartEnabled(bool enable);

    static bool IsSystemLightTheme();

    static bool IsSystemTaskbarHidden();
    static void SetWorkAreaReserveDip(int reserveDip);
    static void SetHideSecondaryTaskbars(bool hide);
    static void SetSystemTaskbarHidden(bool hide);
    static void HideSystemTaskbarAsync(HWND notifyHwnd, UINT notifyMsg);
    static void EnsureTaskbarHookInstalled();
    static void OnExplorerRestarted();
    static void SyncSecondaryTaskbarsOnDisplayChange();
    static void RestoreSystemTaskbar();
    static void ForceRestoreAllTaskbarsAndWorkArea(const RECT* explicitWorkArea = nullptr);
    static void SyncWorkAreaForHiddenTaskbar();
    static void BeginTempTrayAccess();
    static void EndTempTrayAccess();
    static void InstallTaskbarSafetyHooks();

    // 外部轻量看门狗子进程：防 TerminateProcess 强杀 / 致命崩溃导致任务栏永久失踪
    static void EnsureExternalTaskbarWatchdog(const RECT& savedWorkArea);
    static void SignalCleanExitWatchdog();
    static int RunTaskbarWatchdogMode(DWORD parentPid, const std::wstring& cleanExitEventName, const RECT& savedWorkArea, bool hasSavedWorkArea);

private:
    static HWND FindDesktopShellDefView();
};

} // namespace lg
