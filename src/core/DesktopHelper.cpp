#include "core/DesktopHelper.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace lg {

namespace {
constexpr wchar_t kRunRegPath[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValueName[] = L"LiquidGlass";
constexpr WPARAM kToggleDesktopIconsCmd = 0x7402;

struct SavedTrayState {
    LONG_PTR exStyle = 0;
    bool valid = false;
};

std::atomic<bool> g_taskbarHiddenByUs{ false };
std::atomic<bool> g_trayTempUnlocked{ false };
std::atomic<bool> g_updatingWorkArea{ false };
std::atomic<bool> g_safetyHooksInstalled{ false };
std::atomic<ULONGLONG> g_lastInterceptTick{ 0 };
std::mutex g_trayStateMtx;
std::unordered_map<HWND, SavedTrayState> g_savedTrayStates;
RECT g_savedWorkArea{};
bool g_hasSavedWorkArea = false;
HWINEVENTHOOK g_trayWinEventHook = nullptr;

bool IsTrayWindowClass(HWND hwnd) {
    if (!hwnd) {
        return false;
    }
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) == 0) {
        return false;
    }
    return wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0;
}

// 使用 WS_EX_LAYERED | WS_EX_TRANSPARENT + Alpha=0 + 异步 ShowWindowAsync(SW_HIDE)，
// 严禁跨进程同步移动 Shell_TrayWnd 坐标（保留其底边原始位置），同时杜绝可见状态下 SPI_SETWORKAREA 与 explorer.exe 死锁。
void HideSingleTrayWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_trayStateMtx);
        auto& st = g_savedTrayStates[hwnd];
        if (!st.valid) {
            st.exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            st.valid = true;
        }
    }
    const LONG_PTR curEx = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((curEx & WS_EX_LAYERED) == 0) {
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, curEx | WS_EX_LAYERED);
    }
    SetLayeredWindowAttributes(hwnd, 0, 0, LWA_ALPHA);
    if (IsWindowVisible(hwnd)) {
        ShowWindowAsync(hwnd, SW_HIDE);
    }
}

void RestoreSingleTrayWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) {
        return;
    }
    SavedTrayState st{};
    {
        std::lock_guard<std::mutex> lock(g_trayStateMtx);
        auto it = g_savedTrayStates.find(hwnd);
        if (it != g_savedTrayStates.end()) {
            st = it->second;
            g_savedTrayStates.erase(it);
        }
    }
    SetWindowRgn(hwnd, nullptr, TRUE);
    SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
    if (st.valid) {
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, st.exStyle);
    } else {
        const LONG_PTR curEx = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if ((curEx & (WS_EX_LAYERED | WS_EX_TRANSPARENT)) != 0) {
            SetWindowLongPtrW(hwnd, GWL_EXSTYLE, curEx & ~(WS_EX_LAYERED | WS_EX_TRANSPARENT));
        }
    }
    ShowWindowAsync(hwnd, SW_SHOW);
}

void CALLBACK TaskbarWinEventProc(
    HWINEVENTHOOK /*hook*/,
    DWORD event,
    HWND hwnd,
    LONG idObject,
    LONG idChild,
    DWORD /*idEventThread*/,
    DWORD /*dwmsEventTime*/) {
    if (event != EVENT_OBJECT_SHOW || idObject != OBJID_WINDOW || idChild != CHILDID_SELF || !hwnd) {
        return;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId()) {
        return;
    }
    if (!g_taskbarHiddenByUs.load(std::memory_order_acquire) ||
        g_trayTempUnlocked.load(std::memory_order_acquire)) {
        return;
    }
    if (!IsTrayWindowClass(hwnd)) {
        return;
    }
    // 50ms 节流防重入，杜绝与 explorer.exe 互相触发消息风暴
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG prev = g_lastInterceptTick.load(std::memory_order_relaxed);
    if (now - prev < 50) {
        return;
    }
    g_lastInterceptTick.store(now, std::memory_order_relaxed);
    std::thread([hwnd]() {
        HideSingleTrayWindow(hwnd);
    }).detach();
}

void InstallTrayWinEventHook() {
    if (g_trayWinEventHook) {
        return;
    }
    DWORD explorerPid = 0;
    if (HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
        GetWindowThreadProcessId(mainTray, &explorerPid);
    }
    // 仅监听 EVENT_OBJECT_SHOW（严禁挂 EVENT_OBJECT_LOCATIONCHANGE 范围，避免高频事件洪泛）
    g_trayWinEventHook = SetWinEventHook(
        EVENT_OBJECT_SHOW,
        EVENT_OBJECT_SHOW,
        nullptr,
        &TaskbarWinEventProc,
        explorerPid,
        0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
}

void UninstallTrayWinEventHook() {
    if (g_trayWinEventHook) {
        UnhookWinEvent(g_trayWinEventHook);
        g_trayWinEventHook = nullptr;
    }
}

void ExpandWorkAreaToFullMonitor() {
    if (g_updatingWorkArea.exchange(true)) {
        return;
    }
    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hMon, &mi)) {
        {
            std::lock_guard<std::mutex> lock(g_trayStateMtx);
            if (!g_hasSavedWorkArea) {
                g_savedWorkArea = mi.rcWork;
                g_hasSavedWorkArea = true;
            }
        }
        RECT fullRc = mi.rcMonitor;
        if (mi.rcWork.left != fullRc.left || mi.rcWork.top != fullRc.top ||
            mi.rcWork.right != fullRc.right || mi.rcWork.bottom != fullRc.bottom) {
            // 不使用同步广播 SPIF_SENDCHANGE（防止阻塞在繁忙窗口上造成跨进程死锁），改为异步广播
            SystemParametersInfoW(SPI_SETWORKAREA, 0, &fullRc, 0);
            PostMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, SPI_SETWORKAREA, 0);
        }
    }
    g_updatingWorkArea.store(false);
}

void RestoreSavedWorkArea() {
    if (g_updatingWorkArea.exchange(true)) {
        return;
    }
    RECT restoreRc{};
    bool hasSaved = false;
    {
        std::lock_guard<std::mutex> lock(g_trayStateMtx);
        if (g_hasSavedWorkArea) {
            restoreRc = g_savedWorkArea;
            g_hasSavedWorkArea = false;
            hasSaved = true;
        }
    }
    if (hasSaved && restoreRc.right > restoreRc.left && restoreRc.bottom > restoreRc.top) {
        SystemParametersInfoW(SPI_SETWORKAREA, 0, &restoreRc, 0);
        PostMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, SPI_SETWORKAREA, 0);
    }
    g_updatingWorkArea.store(false);
}

void ApplyTaskbarVisibility(bool show) {
    if (show) {
        UninstallTrayWinEventHook();
        if (HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
            RestoreSingleTrayWindow(mainTray);
        }
        HWND secTray = nullptr;
        while ((secTray = FindWindowExW(nullptr, secTray, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
            RestoreSingleTrayWindow(secTray);
        }
        RestoreSavedWorkArea();
    } else {
        if (HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
            HideSingleTrayWindow(mainTray);
        }
        HWND secTray = nullptr;
        while ((secTray = FindWindowExW(nullptr, secTray, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
            HideSingleTrayWindow(secTray);
        }
        InstallTrayWinEventHook();
        ExpandWorkAreaToFullMonitor();
    }
}

void EmergencyRestoreTaskbar() noexcept {
    if (g_taskbarHiddenByUs.exchange(false)) {
        g_trayTempUnlocked.store(false);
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
        g_trayTempUnlocked.store(false);
        ApplyTaskbarVisibility(true);
    }
}

void DesktopHelper::HideSystemTaskbarAsync(HWND notifyHwnd, UINT notifyMsg) {
    InstallTaskbarSafetyHooks();
    g_taskbarHiddenByUs.store(true, std::memory_order_release);
    // 绝不在主 UI 线程同步对 explorer.exe 的 Shell_TrayWnd 调 SetWindowLongPtrW / SPI_SETWORKAREA，
    // 彻底杜绝启动时与 TaskbarTap 注入视觉树互等导致的 10~25s 卡死。
    std::thread([notifyHwnd, notifyMsg]() {
        Sleep(800);
        if (!g_taskbarHiddenByUs.load(std::memory_order_acquire)) {
            return;
        }
        if (HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
            HideSingleTrayWindow(mainTray);
        }
        HWND secTray = nullptr;
        while ((secTray = FindWindowExW(nullptr, secTray, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
            HideSingleTrayWindow(secTray);
        }
        ExpandWorkAreaToFullMonitor();
        if (notifyHwnd && IsWindow(notifyHwnd)) {
            PostMessageW(notifyHwnd, notifyMsg, 0, 0);
        }
    }).detach();
}

void DesktopHelper::EnsureTaskbarHookInstalled() {
    if (g_taskbarHiddenByUs.load(std::memory_order_acquire)) {
        InstallTrayWinEventHook();
    }
}

void DesktopHelper::RestoreSystemTaskbar() {
    g_taskbarHiddenByUs.store(false);
    g_trayTempUnlocked.store(false);
    ApplyTaskbarVisibility(true);
}

void DesktopHelper::SyncWorkAreaForHiddenTaskbar() {
    if (!g_taskbarHiddenByUs.load(std::memory_order_acquire)) {
        return;
    }
    ExpandWorkAreaToFullMonitor();
}

void DesktopHelper::BeginTempTrayAccess() {
    if (!g_taskbarHiddenByUs.load(std::memory_order_acquire)) {
        return;
    }
    g_trayTempUnlocked.store(true, std::memory_order_release);
    if (HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
        const LONG_PTR curEx = GetWindowLongPtrW(mainTray, GWL_EXSTYLE);
        if ((curEx & WS_EX_LAYERED) == 0) {
            SetWindowLongPtrW(mainTray, GWL_EXSTYLE, curEx | WS_EX_LAYERED);
        }
        SetLayeredWindowAttributes(mainTray, 0, 0, LWA_ALPHA);
        ShowWindowAsync(mainTray, SW_SHOWNOACTIVATE);
    }
}

void DesktopHelper::EndTempTrayAccess() {
    g_trayTempUnlocked.store(false, std::memory_order_release);
    if (!g_taskbarHiddenByUs.load(std::memory_order_acquire)) {
        return;
    }
    if (HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
        HideSingleTrayWindow(mainTray);
    }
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
