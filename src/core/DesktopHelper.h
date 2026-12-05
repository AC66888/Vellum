#pragma once

#include <windows.h>

namespace lg {

class DesktopHelper {
public:
    static bool AreDesktopIconsVisible();
    static bool ToggleDesktopIcons();

    static bool IsAutoStartEnabled();
    static bool SetAutoStartEnabled(bool enable);

    static bool IsSystemLightTheme();

    static bool IsSystemTaskbarHidden();
    static void SetSystemTaskbarHidden(bool hide);
    static void RestoreSystemTaskbar();
    static void InstallTaskbarSafetyHooks();

private:
    static HWND FindDesktopShellDefView();
};

} // namespace lg
