#include "core/DesktopHelper.h"

#include <atomic>
#include <cstdlib>
#include <exception>
#include <string>

namespace lg {

namespace {
constexpr wchar_t kRunRegPath[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValueName[] = L"LiquidGlass";
constexpr WPARAM kToggleDesktopIconsCmd = 0x7402;

std::atomic<bool> g_taskbarHiddenByUs{ false };
std::atomic<bool> g_safetyHooksInstalled{ false };

void ApplyTaskbarVisibility(bool show) {
    const int cmd = show ? SW_SHOW : SW_HIDE;
    if (HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
        if (show) {
            SetWindowRgn(mainTray, nullptr, TRUE);
        }
        ShowWindow(mainTray, cmd);
    }
    HWND secTray = nullptr;
    while ((secTray = FindWindowExW(nullptr, secTray, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        if (show) {
            SetWindowRgn(secTray, nullptr, TRUE);
        }
        ShowWindow(secTray, cmd);
    }
}

void EmergencyRestoreTaskbar() noexcept {
    if (g_taskbarHiddenByUs.exchange(false)) {
        ApplyTaskbarVisibility(true);
    }
}

LONG WINAPI TaskbarUnhandledExceptionFilter(EXCEPTION_POINTERS* /*ex*/) {
    EmergencyRestoreTaskbar();
    return EXCEPTION_CONTINUE_SEARCH;
}

BOOL WINAPI TaskbarConsoleCtrlHandler(DWORD /*ctrlType*/) {
    EmergencyRestoreTaskbar();
    return FALSE;
}
} // namespace

HWND DesktopHelper::FindDesktopShellDefView() {
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (progman) {
        HWND defView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
        if (defView) {
            return defView;
        }
    }

    HWND worker = nullptr;
    while ((worker = FindWindowExW(nullptr, worker, L"WorkerW", nullptr)) != nullptr) {
        HWND defView = FindWindowExW(worker, nullptr, L"SHELLDLL_DefView", nullptr);
        if (defView) {
            return defView;
        }
    }

    return nullptr;
}

bool DesktopHelper::AreDesktopIconsVisible() {
    HWND defView = FindDesktopShellDefView();
    if (!defView) {
        return true;
    }
    HWND listView = FindWindowExW(defView, nullptr, L"SysListView32", nullptr);
    if (!listView) {
        return true;
    }
    return IsWindowVisible(listView) != FALSE;
}

bool DesktopHelper::ToggleDesktopIcons() {
    HWND defView = FindDesktopShellDefView();
    if (!defView) {
        return false;
    }
    return PostMessageW(defView, WM_COMMAND, kToggleDesktopIconsCmd, 0) != FALSE;
}

bool DesktopHelper::IsAutoStartEnabled() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegPath, 0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD size = 0;
    LONG status = RegQueryValueExW(hKey, kRunValueName, nullptr, &type, nullptr, &size);
    RegCloseKey(hKey);
    return status == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ) && size > sizeof(wchar_t);
}

bool DesktopHelper::SetAutoStartEnabled(bool enable) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegPath, 0, KEY_SET_VALUE, &hKey) != ERROR_SUCCESS) {
        return false;
    }

    LONG status = ERROR_SUCCESS;
    if (enable) {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        std::wstring value = L"\"";
        value += exePath;
        value += L"\"";
        status = RegSetValueExW(
            hKey,
            kRunValueName,
            0,
            REG_SZ,
            reinterpret_cast<const BYTE*>(value.c_str()),
            static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    } else {
        status = RegDeleteValueW(hKey, kRunValueName);
        if (status == ERROR_FILE_NOT_FOUND) {
            status = ERROR_SUCCESS;
        }
    }

    RegCloseKey(hKey);
    return status == ERROR_SUCCESS;
}

bool DesktopHelper::IsSystemLightTheme() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            0,
            KEY_READ,
            &hKey) != ERROR_SUCCESS) {
        return false;
    }

    DWORD value = 0;
    DWORD size = sizeof(value);
    LONG status = RegQueryValueExW(hKey, L"AppsUseLightTheme", nullptr, nullptr, reinterpret_cast<LPBYTE>(&value), &size);
    RegCloseKey(hKey);
    return status == ERROR_SUCCESS && value != 0;
}

bool DesktopHelper::IsSystemTaskbarHidden() {
    if (g_taskbarHiddenByUs.load()) {
        return true;
    }
    HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr);
    return mainTray && !IsWindowVisible(mainTray);
}

void DesktopHelper::SetSystemTaskbarHidden(bool hide) {
    InstallTaskbarSafetyHooks();
    if (hide) {
        g_taskbarHiddenByUs.store(true);
        ApplyTaskbarVisibility(false);
    } else {
        g_taskbarHiddenByUs.store(false);
        ApplyTaskbarVisibility(true);
    }
}

void DesktopHelper::RestoreSystemTaskbar() {
    g_taskbarHiddenByUs.store(false);
    ApplyTaskbarVisibility(true);
}

void DesktopHelper::InstallTaskbarSafetyHooks() {
    if (g_safetyHooksInstalled.exchange(true)) {
        return;
    }
    std::atexit(&EmergencyRestoreTaskbar);
    std::set_terminate([]() {
        EmergencyRestoreTaskbar();
        std::abort();
    });
    SetUnhandledExceptionFilter(&TaskbarUnhandledExceptionFilter);
    SetConsoleCtrlHandler(&TaskbarConsoleCtrlHandler, TRUE);
}

} // namespace lg
