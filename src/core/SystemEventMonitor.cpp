#include "core/SystemEventMonitor.h"

#include <shellapi.h>
#include <cstring>

namespace lg {

SystemEventMonitor* SystemEventMonitor::s_instance = nullptr;

SystemEventMonitor::~SystemEventMonitor() {
    Shutdown();
}

bool SystemEventMonitor::Initialize(Callbacks callbacks) {
    m_callbacks = std::move(callbacks);
    s_instance = this;

    constexpr DWORD flags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
    m_hookForeground = SetWinEventHook(
        EVENT_SYSTEM_FOREGROUND,
        EVENT_SYSTEM_FOREGROUND,
        nullptr,
        &SystemEventMonitor::WinEventProc,
        0,
        0,
        flags);

    m_hookLocation = SetWinEventHook(
        EVENT_OBJECT_LOCATIONCHANGE,
        EVENT_OBJECT_LOCATIONCHANGE,
        nullptr,
        &SystemEventMonitor::WinEventProc,
        0,
        0,
        flags);

    m_hookMoveSize = SetWinEventHook(
        EVENT_SYSTEM_MOVESIZEEND,
        EVENT_SYSTEM_MOVESIZEEND,
        nullptr,
        &SystemEventMonitor::WinEventProc,
        0,
        0,
        flags);

    m_hookObjectLifecycle = SetWinEventHook(
        EVENT_OBJECT_CREATE,
        EVENT_OBJECT_DESTROY,
        nullptr,
        &SystemEventMonitor::WinEventProc,
        0,
        0,
        flags);

    m_isFullscreen = DetectFullscreenState();
    return m_hookForeground != nullptr;
}

void SystemEventMonitor::Shutdown() {
    if (m_hookForeground) {
        UnhookWinEvent(m_hookForeground);
        m_hookForeground = nullptr;
    }
    if (m_hookLocation) {
        UnhookWinEvent(m_hookLocation);
        m_hookLocation = nullptr;
    }
    if (m_hookMoveSize) {
        UnhookWinEvent(m_hookMoveSize);
        m_hookMoveSize = nullptr;
    }
    if (m_hookObjectLifecycle) {
        UnhookWinEvent(m_hookObjectLifecycle);
        m_hookObjectLifecycle = nullptr;
    }
    if (s_instance == this) {
        s_instance = nullptr;
    }
}

void CALLBACK SystemEventMonitor::WinEventProc(
    HWINEVENTHOOK /*hWinEventHook*/,
    DWORD event,
    HWND hwnd,
    LONG idObject,
    LONG idChild,
    DWORD /*idEventThread*/,
    DWORD /*dwmsEventTime*/) {
    if (s_instance) {
        s_instance->HandleWinEvent(event, hwnd, idObject, idChild);
    }
}

void SystemEventMonitor::HandleWinEvent(DWORD event, HWND hwnd, LONG idObject, LONG idChild) {
    if (event == EVENT_OBJECT_CREATE || event == EVENT_OBJECT_DESTROY) {
        if (idObject == OBJID_WINDOW && idChild == CHILDID_SELF && hwnd != nullptr) {
            // 仅顶层无父窗口变化时通知刷新运行指示点
            if (GetAncestor(hwnd, GA_ROOT) == hwnd) {
                if (m_callbacks.onRunningAppsChanged) {
                    m_callbacks.onRunningAppsChanged();
                }
            }
        }
        return;
    }

    if (event == EVENT_OBJECT_LOCATIONCHANGE) {
        if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF) {
            return;
        }
        if (hwnd != GetForegroundWindow()) {
            return;
        }
    }

    if (event == EVENT_SYSTEM_FOREGROUND) {
        if (m_callbacks.onForegroundChanged) {
            m_callbacks.onForegroundChanged(hwnd);
        }
        if (IsDesktopHostWindow(hwnd)) {
            if (m_callbacks.onDesktopShown) {
                m_callbacks.onDesktopShown();
            }
        }
        if (m_callbacks.onRunningAppsChanged) {
            m_callbacks.onRunningAppsChanged();
        }
    }

    ReevaluateFullscreen();
}

void SystemEventMonitor::ReevaluateFullscreen() {
    bool nowFullscreen = DetectFullscreenState();
    if (nowFullscreen != m_isFullscreen) {
        m_isFullscreen = nowFullscreen;
        if (m_callbacks.onFullscreenChanged) {
            m_callbacks.onFullscreenChanged(m_isFullscreen);
        }
    }
}

bool SystemEventMonitor::DetectFullscreenState() const {
    QUERY_USER_NOTIFICATION_STATE state = QUNS_ACCEPTS_NOTIFICATIONS;
    if (SUCCEEDED(SHQueryUserNotificationState(&state))) {
        if (state == QUNS_RUNNING_D3D_FULL_SCREEN ||
            state == QUNS_BUSY ||
            state == QUNS_PRESENTATION_MODE) {
            return true;
        }
    }

    HWND fg = GetForegroundWindow();
    if (!fg || !IsWindowVisible(fg) || IsIconic(fg)) {
        return false;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == GetCurrentProcessId()) {
        return false;
    }

    if (IsDesktopHostWindow(fg) || IsShellOrSystemWindow(fg)) {
        return false;
    }

    RECT rc{};
    if (!GetWindowRect(fg, &rc)) {
        return false;
    }

    HMONITOR monitor = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(monitor, &mi)) {
        return false;
    }

    bool coversMonitor =
        rc.left <= mi.rcMonitor.left &&
        rc.top <= mi.rcMonitor.top &&
        rc.right >= mi.rcMonitor.right &&
        rc.bottom >= mi.rcMonitor.bottom;

    if (!coversMonitor) {
        return false;
    }

    // 无边框全屏窗口通常不具备完整标题栏样式或属于 Popup
    LONG_PTR style = GetWindowLongPtrW(fg, GWL_STYLE);
    bool hasCaption = (style & WS_CAPTION) == WS_CAPTION;
    bool hasThickFrame = (style & WS_THICKFRAME) != 0;
    return !hasCaption || !hasThickFrame;
}

bool SystemEventMonitor::IsDesktopHostWindow(HWND hwnd) {
    if (!hwnd) {
        return false;
    }
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) == 0) {
        return false;
    }
    if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0) {
        if (FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr) != nullptr) {
            return true;
        }
        return wcscmp(cls, L"Progman") == 0;
    }
    return false;
}

bool SystemEventMonitor::IsShellOrSystemWindow(HWND hwnd) {
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) == 0) {
        return false;
    }
    return wcscmp(cls, L"Shell_TrayWnd") == 0 ||
           wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
           wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0 ||
           wcscmp(cls, L"ApplicationFrameWindow") == 0;
}

} // namespace lg
