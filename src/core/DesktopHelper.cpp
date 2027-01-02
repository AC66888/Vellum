#include "core/DesktopHelper.h"
#include "core/WorkerPool.h"

#include <shellscalingapi.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <string>
#include <unordered_map>

#pragma comment(lib, "shcore.lib")

namespace lg {

namespace {
constexpr wchar_t kRunRegPath[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValueName[] = L"Vellum";
constexpr wchar_t kLegacyRunValueName[] = L"LiquidGlass";
constexpr WPARAM kToggleDesktopIconsCmd = 0x7402;
constexpr int kDefaultReserveBarDip = 68;

struct SavedTrayState {
    LONG_PTR exStyle = 0;
    bool valid = false;
};

std::atomic<bool> g_taskbarHiddenByUs{ false };
std::atomic<bool> g_trayTempUnlocked{ false };
std::mutex g_workAreaMtx;
std::atomic<bool> g_safetyHooksInstalled{ false };
std::atomic<bool> g_hideSecondaryTaskbars{ false };
std::atomic<int> g_workAreaReserveDip{ kDefaultReserveBarDip };
std::mutex g_trayStateMtx;
std::unordered_map<HWND, SavedTrayState> g_savedTrayStates;
std::unordered_map<HWND, ULONGLONG> g_lastInterceptByHwnd;
RECT g_savedWorkArea{};
RECT g_savedMonitorRect{};
bool g_hasSavedWorkArea = false;
HWINEVENTHOOK g_trayWinEventHook = nullptr;
DWORD g_hookedExplorerPid = 0;

// 外部看门狗子进程控制句柄（正常退出时置位 g_watchdogCleanEvent 让子进程静默退出）
std::mutex g_watchdogMtx;
HANDLE g_watchdogCleanEvent = nullptr;
HANDLE g_watchdogProcess = nullptr;

bool IsTrayWindowClass(HWND hwnd) {
    if (!hwnd) {
        return false;
    }
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) == 0) {
        return false;
    }
    if (wcscmp(cls, L"Shell_TrayWnd") == 0) {
        return true;
    }
    if (g_hideSecondaryTaskbars.load(std::memory_order_acquire) &&
        wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0) {
        return true;
    }
    return false;
}

// 严守红线：仅使用 WS_EX_LAYERED + Alpha=0 + ShowWindowAsync(SW_HIDE)，
// 绝不加 WS_EX_TRANSPARENT 或跨进程同步移动 Shell_TrayWnd 坐标。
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
    const ULONGLONG now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lock(g_trayStateMtx);
        auto& prev = g_lastInterceptByHwnd[hwnd];
        if (now - prev < 50) {
            return;
        }
        prev = now;
    }
    WorkerPool::Instance().Post([hwnd]() {
        // 二次检查，防止退出或刚恢复原生任务栏后被延迟任务重新隐藏
        if (!g_taskbarHiddenByUs.load(std::memory_order_acquire) ||
            g_trayTempUnlocked.load(std::memory_order_acquire)) {
            return;
        }
        HideSingleTrayWindow(hwnd);
    });
}

void InstallTrayWinEventHook() {
    DWORD explorerPid = 0;
    if (HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
        GetWindowThreadProcessId(mainTray, &explorerPid);
    }
    if (g_trayWinEventHook && g_hookedExplorerPid == explorerPid && explorerPid != 0) {
        return;
    }
    if (g_trayWinEventHook) {
        UnhookWinEvent(g_trayWinEventHook);
        g_trayWinEventHook = nullptr;
        g_hookedExplorerPid = 0;
    }
    g_trayWinEventHook = SetWinEventHook(
        EVENT_OBJECT_SHOW,
        EVENT_OBJECT_SHOW,
        nullptr,
        &TaskbarWinEventProc,
        explorerPid,
        0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    if (g_trayWinEventHook) {
        g_hookedExplorerPid = explorerPid;
    }
}

void UninstallTrayWinEventHook() {
    if (g_trayWinEventHook) {
        UnhookWinEvent(g_trayWinEventHook);
        g_trayWinEventHook = nullptr;
    }
    g_hookedExplorerPid = 0;
}

bool SameRect(const RECT& a, const RECT& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

UINT QueryMonitorDpi(HMONITOR hMon) {
    UINT dpiX = 96;
    UINT dpiY = 96;
    if (hMon && SUCCEEDED(GetDpiForMonitor(hMon, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) && dpiX >= 72) {
        return dpiX;
    }
    const UINT sysDpi = GetDpiForSystem();
    return sysDpi >= 72 ? sysDpi : 96;
}

void UpdatePrimaryWorkAreaForHiddenTaskbar() {
    RECT savedForWatchdog{};
    bool needSpawnWatchdog = false;
    {
        std::lock_guard<std::mutex> waLock(g_workAreaMtx);
        if (!g_taskbarHiddenByUs.load(std::memory_order_acquire)) {
            return;
        }
        HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hMon, &mi)) {
            {
                std::lock_guard<std::mutex> lock(g_trayStateMtx);
                // 仅在首次记录或主屏分辨率发生变化时刷新原始工作区基线，避免退出时写回旧分辨率坐标
                if (!g_hasSavedWorkArea || !SameRect(g_savedMonitorRect, mi.rcMonitor)) {
                    g_savedMonitorRect = mi.rcMonitor;
                    g_savedWorkArea = mi.rcWork;
                    g_hasSavedWorkArea = true;
                }
                savedForWatchdog = g_savedWorkArea;
                needSpawnWatchdog = true;
            }

            const int reserveDip = std::clamp(g_workAreaReserveDip.load(std::memory_order_acquire), 0, 140);
            const float dpiScale = static_cast<float>(QueryMonitorDpi(hMon)) / 96.0f;
            const LONG reservePx = (reserveDip > 0)
                ? static_cast<LONG>(std::lround(static_cast<float>(reserveDip) * dpiScale))
                : 0;

            RECT targetRc = mi.rcMonitor;
            if (reservePx > 0 && (targetRc.bottom - targetRc.top) > reservePx + 200) {
                targetRc.bottom -= reservePx;
            }

            if (!SameRect(mi.rcWork, targetRc)) {
                SystemParametersInfoW(SPI_SETWORKAREA, 0, &targetRc, 0);
                PostMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, SPI_SETWORKAREA, 0);
            }
        }
    }

    if (needSpawnWatchdog && g_taskbarHiddenByUs.load(std::memory_order_acquire)) {
        DesktopHelper::EnsureExternalTaskbarWatchdog(savedForWatchdog);
    }
}

void RestoreSavedWorkArea(const RECT* explicitWorkArea = nullptr) {
    std::lock_guard<std::mutex> waLock(g_workAreaMtx);
    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    const bool hasMon = GetMonitorInfoW(hMon, &mi) != FALSE;

    auto fitsCurrentMonitor = [&](const RECT& rc) -> bool {
        if (rc.right <= rc.left || rc.bottom <= rc.top) {
            return false;
        }
        if (!hasMon) {
            return true;
        }
        return rc.left >= mi.rcMonitor.left && rc.top >= mi.rcMonitor.top &&
               rc.right <= mi.rcMonitor.right && rc.bottom <= mi.rcMonitor.bottom;
    };

    RECT restoreRc{};
    bool hasSaved = false;
    if (explicitWorkArea && fitsCurrentMonitor(*explicitWorkArea)) {
        restoreRc = *explicitWorkArea;
        hasSaved = true;
    } else {
        std::lock_guard<std::mutex> lock(g_trayStateMtx);
        if (g_hasSavedWorkArea && (!hasMon || SameRect(g_savedMonitorRect, mi.rcMonitor)) && fitsCurrentMonitor(g_savedWorkArea)) {
            restoreRc = g_savedWorkArea;
            hasSaved = true;
        }
        g_hasSavedWorkArea = false;
    }

    if (!hasSaved && hasMon) {
        // 兜底：若分辨率已切换或由独立 --restore-taskbar 进程调用，按当前屏尺寸 + 原生 Shell_TrayWnd 高度推算合法工作区
        restoreRc = mi.rcMonitor;
        if (HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
            RECT tr{};
            if (GetWindowRect(mainTray, &tr) && tr.bottom > tr.top) {
                const LONG th = tr.bottom - tr.top;
                if (th > 20 && th < 160 && tr.bottom >= mi.rcMonitor.bottom - 4) {
                    restoreRc.bottom = mi.rcMonitor.bottom - th;
                }
            }
        }
        hasSaved = true;
    }

    if (hasSaved && restoreRc.right > restoreRc.left && restoreRc.bottom > restoreRc.top) {
        SystemParametersInfoW(SPI_SETWORKAREA, 0, &restoreRc, 0);
        PostMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, SPI_SETWORKAREA, 0);
    }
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
        const bool hideSecondary = g_hideSecondaryTaskbars.load(std::memory_order_acquire);
        HWND secTray = nullptr;
        while ((secTray = FindWindowExW(nullptr, secTray, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
            if (hideSecondary) {
                HideSingleTrayWindow(secTray);
            } else {
                RestoreSingleTrayWindow(secTray);
            }
        }
        InstallTrayWinEventHook();
        UpdatePrimaryWorkAreaForHiddenTaskbar();
    }
}

void EmergencyRestoreTaskbar() noexcept {
    if (g_taskbarHiddenByUs.exchange(false)) {
        g_trayTempUnlocked.store(false);
        // 崩溃/信号回调上下文不碰 std::mutex 与跨线程 UnhookWinEvent，避免死锁，直接尽力恢复窗口可见
        if (HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
            SetLayeredWindowAttributes(mainTray, 0, 255, LWA_ALPHA);
            const LONG_PTR ex = GetWindowLongPtrW(mainTray, GWL_EXSTYLE);
            SetWindowLongPtrW(mainTray, GWL_EXSTYLE, ex & ~(WS_EX_LAYERED | WS_EX_TRANSPARENT));
            ShowWindowAsync(mainTray, SW_SHOW);
        }
        HWND secTray = nullptr;
        while ((secTray = FindWindowExW(nullptr, secTray, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
            SetLayeredWindowAttributes(secTray, 0, 255, LWA_ALPHA);
            const LONG_PTR ex = GetWindowLongPtrW(secTray, GWL_EXSTYLE);
            SetWindowLongPtrW(secTray, GWL_EXSTYLE, ex & ~(WS_EX_LAYERED | WS_EX_TRANSPARENT));
            ShowWindowAsync(secTray, SW_SHOW);
        }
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
    auto hasValue = [&](const wchar_t* name) -> bool {
        DWORD type = 0;
        DWORD size = 0;
        LONG st = RegQueryValueExW(hKey, name, nullptr, &type, nullptr, &size);
        return st == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ) && size > sizeof(wchar_t);
    };
    const bool enabled = hasValue(kRunValueName) || hasValue(kLegacyRunValueName);
    RegCloseKey(hKey);
    return enabled;
}

void DesktopHelper::SyncAutoStartExecutablePath() {
    if (!IsAutoStartEnabled()) {
        return;
    }
    // 移动便携目录后自动将 HKCU Run 指向当前 Vellum.exe 绝对路径并清理旧 LiquidGlass 键
    SetAutoStartEnabled(true);
}

bool DesktopHelper::SetAutoStartEnabled(bool enable) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegPath, 0, KEY_SET_VALUE, &hKey) != ERROR_SUCCESS) {
        return false;
    }

    // 统一迁移到 Vellum 键名，并清理历史 LiquidGlass 键，避免双重自启
    RegDeleteValueW(hKey, kLegacyRunValueName);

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

void DesktopHelper::SetWorkAreaReserveDip(int reserveDip) {
    g_workAreaReserveDip.store(std::clamp(reserveDip, 0, 140), std::memory_order_release);
    if (g_taskbarHiddenByUs.load(std::memory_order_acquire)) {
        UpdatePrimaryWorkAreaForHiddenTaskbar();
    }
}

void DesktopHelper::SetHideSecondaryTaskbars(bool hide) {
    const bool prev = g_hideSecondaryTaskbars.exchange(hide, std::memory_order_acq_rel);
    if (prev == hide || !g_taskbarHiddenByUs.load(std::memory_order_acquire)) {
        return;
    }
    HWND secTray = nullptr;
    while ((secTray = FindWindowExW(nullptr, secTray, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        if (hide) {
            HideSingleTrayWindow(secTray);
        } else {
            RestoreSingleTrayWindow(secTray);
        }
    }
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
        SignalCleanExitWatchdog();
    }
}

void DesktopHelper::HideSystemTaskbarAsync(HWND notifyHwnd, UINT notifyMsg) {
    InstallTaskbarSafetyHooks();
    g_taskbarHiddenByUs.store(true, std::memory_order_release);
    WorkerPool::Instance().Post([notifyHwnd, notifyMsg]() {
        Sleep(800);
        if (!g_taskbarHiddenByUs.load(std::memory_order_acquire)) {
            return;
        }
        if (HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
            HideSingleTrayWindow(mainTray);
        }
        if (g_hideSecondaryTaskbars.load(std::memory_order_acquire)) {
            HWND secTray = nullptr;
            while ((secTray = FindWindowExW(nullptr, secTray, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
                HideSingleTrayWindow(secTray);
            }
        }
        UpdatePrimaryWorkAreaForHiddenTaskbar();
        if (notifyHwnd && IsWindow(notifyHwnd)) {
            PostMessageW(notifyHwnd, notifyMsg, 0, 0);
        }
    });
}

void DesktopHelper::EnsureTaskbarHookInstalled() {
    if (g_taskbarHiddenByUs.load(std::memory_order_acquire)) {
        InstallTrayWinEventHook();
    }
}

void DesktopHelper::OnExplorerRestarted() {
    {
        std::lock_guard<std::mutex> lock(g_trayStateMtx);
        g_savedTrayStates.clear();
        g_lastInterceptByHwnd.clear();
    }
    UninstallTrayWinEventHook();
    if (g_taskbarHiddenByUs.load(std::memory_order_acquire)) {
        ApplyTaskbarVisibility(false);
    }
}

void DesktopHelper::SyncSecondaryTaskbarsOnDisplayChange() {
    if (!g_taskbarHiddenByUs.load(std::memory_order_acquire)) {
        return;
    }
    const bool hideSecondary = g_hideSecondaryTaskbars.load(std::memory_order_acquire);
    HWND secTray = nullptr;
    while ((secTray = FindWindowExW(nullptr, secTray, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        if (hideSecondary) {
            HideSingleTrayWindow(secTray);
        } else {
            RestoreSingleTrayWindow(secTray);
        }
    }
}

void DesktopHelper::RestoreSystemTaskbar() {
    g_taskbarHiddenByUs.store(false);
    g_trayTempUnlocked.store(false);
    ApplyTaskbarVisibility(true);
    SignalCleanExitWatchdog();
}

void DesktopHelper::ForceRestoreAllTaskbarsAndWorkArea(const RECT* explicitWorkArea) {
    UninstallTrayWinEventHook();
    g_taskbarHiddenByUs.store(false);
    g_trayTempUnlocked.store(false);
    if (HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
        RestoreSingleTrayWindow(mainTray);
    }
    HWND secTray = nullptr;
    while ((secTray = FindWindowExW(nullptr, secTray, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        RestoreSingleTrayWindow(secTray);
    }
    RestoreSavedWorkArea(explicitWorkArea);
}

void DesktopHelper::SyncWorkAreaForHiddenTaskbar() {
    if (!g_taskbarHiddenByUs.load(std::memory_order_acquire)) {
        return;
    }
    UpdatePrimaryWorkAreaForHiddenTaskbar();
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

void DesktopHelper::EnsureExternalTaskbarWatchdog(const RECT& savedWorkArea) {
    std::lock_guard<std::mutex> lock(g_watchdogMtx);
    if (g_watchdogProcess) {
        DWORD exitCode = 0;
        if (GetExitCodeProcess(g_watchdogProcess, &exitCode) && exitCode == STILL_ACTIVE) {
            return;
        }
        CloseHandle(g_watchdogProcess);
        g_watchdogProcess = nullptr;
    }
    if (g_watchdogCleanEvent) {
        CloseHandle(g_watchdogCleanEvent);
        g_watchdogCleanEvent = nullptr;
    }

    const DWORD selfPid = GetCurrentProcessId();
    const std::wstring evName = L"Local\\Vellum_CleanExit_" + std::to_wstring(selfPid);
    g_watchdogCleanEvent = CreateEventW(nullptr, TRUE, FALSE, evName.c_str());
    if (!g_watchdogCleanEvent) {
        return;
    }

    wchar_t exePath[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0) {
        return;
    }

    std::wstring cmd = L"\"";
    cmd += exePath;
    cmd += L"\" --watchdog-pid=";
    cmd += std::to_wstring(selfPid);
    cmd += L" --watchdog-event=";
    cmd += evName;
    if (savedWorkArea.right > savedWorkArea.left && savedWorkArea.bottom > savedWorkArea.top) {
        cmd += L" --workarea=";
        cmd += std::to_wstring(savedWorkArea.left) + L"," +
               std::to_wstring(savedWorkArea.top) + L"," +
               std::to_wstring(savedWorkArea.right) + L"," +
               std::to_wstring(savedWorkArea.bottom);
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmd;
    if (CreateProcessW(
            exePath,
            mutableCmd.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
            nullptr,
            nullptr,
            &si,
            &pi)) {
        CloseHandle(pi.hThread);
        g_watchdogProcess = pi.hProcess;
    }
}

void DesktopHelper::SignalCleanExitWatchdog() {
    std::lock_guard<std::mutex> lock(g_watchdogMtx);
    if (g_watchdogCleanEvent) {
        SetEvent(g_watchdogCleanEvent);
    }
    // 稍作等待让看门狗子进程优雅退出后再关闭句柄，消除 OpenEventW 竞态导致误判崩溃
    if (g_watchdogProcess) {
        WaitForSingleObject(g_watchdogProcess, 150);
        CloseHandle(g_watchdogProcess);
        g_watchdogProcess = nullptr;
    }
    if (g_watchdogCleanEvent) {
        CloseHandle(g_watchdogCleanEvent);
        g_watchdogCleanEvent = nullptr;
    }
}

int DesktopHelper::RunTaskbarWatchdogMode(
    DWORD parentPid,
    const std::wstring& cleanExitEventName,
    const RECT& savedWorkArea,
    bool hasSavedWorkArea) {
    if (parentPid == 0) {
        return 0;
    }
    HANDLE hParent = OpenProcess(SYNCHRONIZE, FALSE, parentPid);
    if (!hParent) {
        // 父进程在守卫拉起前就已意外消失，立即执行急救恢复
        ForceRestoreAllTaskbarsAndWorkArea(hasSavedWorkArea ? &savedWorkArea : nullptr);
        return 0;
    }
    HANDLE hCleanEvent = cleanExitEventName.empty()
        ? nullptr
        : OpenEventW(SYNCHRONIZE, FALSE, cleanExitEventName.c_str());

    if (hCleanEvent) {
        HANDLE handles[2] = { hCleanEvent, hParent };
        const DWORD waitRes = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        CloseHandle(hCleanEvent);
        CloseHandle(hParent);
        if (waitRes == WAIT_OBJECT_0) {
            // 主进程正常退出或手动恢复，守卫静默退出
            return 0;
        }
        // 父进程在未发出 cleanExitEvent 的情况下异常终止/被强杀 -> 立即恢复任务栏！
        ForceRestoreAllTaskbarsAndWorkArea(hasSavedWorkArea ? &savedWorkArea : nullptr);
        return 0;
    }

    WaitForSingleObject(hParent, INFINITE);
    CloseHandle(hParent);
    ForceRestoreAllTaskbarsAndWorkArea(hasSavedWorkArea ? &savedWorkArea : nullptr);
    return 0;
}

} // namespace lg
