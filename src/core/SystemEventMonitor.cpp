#include "core/SystemEventMonitor.h"
#include "core/ClickAuditLog.h"

#include <shellapi.h>
#include <algorithm>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <string>

namespace lg {

namespace {

bool IsScreenshotOrOverlayWindow(HWND hwnd, DWORD pid) {
    if (!hwnd) {
        return false;
    }
    // 明确排除带有 WS_EX_LAYERED / WS_EX_TOOLWINDOW 的置顶覆盖层（各类截图遮罩、屏幕取色、浮窗）
    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((exStyle & (WS_EX_LAYERED | WS_EX_TOOLWINDOW)) != 0) {
        return true;
    }

    wchar_t cls[128]{};
    if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) > 0) {
        if (wcsstr(cls, L"ScreenClipping") != nullptr ||
            wcsstr(cls, L"Snipper") != nullptr ||
            wcsstr(cls, L"Snipaste") != nullptr ||
            wcsstr(cls, L"PixPin") != nullptr ||
            wcsstr(cls, L"ScreenShot") != nullptr ||
            wcsstr(cls, L"CaptureWnd") != nullptr ||
            wcscmp(cls, L"TXGuiFoundation") == 0) {
            return true;
        }
    }
    wchar_t title[128]{};
    if (GetWindowTextW(hwnd, title, ARRAYSIZE(title)) > 0) {
        if (wcsstr(title, L"截图") != nullptr ||
            wcsstr(title, L"Snipping") != nullptr ||
            wcsstr(title, L"Screen Clipping") != nullptr) {
            return true;
        }
    }

    if (pid != 0) {
        HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (hProc) {
            wchar_t path[MAX_PATH]{};
            DWORD sz = MAX_PATH;
            bool match = false;
            if (QueryFullProcessImageNameW(hProc, 0, path, &sz)) {
                std::wstring exe = std::filesystem::path(path).filename().wstring();
                std::transform(exe.begin(), exe.end(), exe.begin(), [](wchar_t c) {
                    return static_cast<wchar_t>(std::towlower(c));
                });
                if (exe == L"screenclippinghost.exe" ||
                    exe == L"snippingtool.exe" ||
                    exe == L"snipaste.exe" ||
                    exe == L"pixpin.exe" ||
                    exe == L"sharex.exe" ||
                    exe == L"fscapture.exe" ||
                    exe == L"flameshot.exe" ||
                    exe == L"greenshot.exe" ||
                    exe == L"picpick.exe" ||
                    exe == L"lightshot.exe" ||
                    exe == L"wechat.exe" ||
                    exe == L"weixin.exe" ||
                    exe == L"qq.exe" ||
                    exe == L"tim.exe" ||
                    exe == L"wxwork.exe") {
                    match = true;
                }
            }
            CloseHandle(hProc);
            if (match) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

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

    // 轻量全局键盘钩子：仅在全屏/游戏模式下监听 Win 键松开，实现「按 Win 键呼出状态栏/Dock/灵动岛」，绝不拦截按键
    m_hookKeyboard = SetWindowsHookExW(WH_KEYBOARD_LL, &SystemEventMonitor::LowLevelKeyboardProc, nullptr, 0);

    // 轻量隐藏消息窗用于 180ms 退出全屏防抖定时器，消除切屏 100~133ms 内 0<->1 闪跳
    WNDCLASSEXW dwc{};
    dwc.cbSize = sizeof(dwc);
    dwc.lpfnWndProc = &SystemEventMonitor::DebounceWndProc;
    dwc.hInstance = GetModuleHandleW(nullptr);
    dwc.lpszClassName = L"LiquidGlassFsDebounce";
    RegisterClassExW(&dwc);
    m_debounceHwnd = CreateWindowExW(0, L"LiquidGlassFsDebounce", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, dwc.hInstance, nullptr);

    m_isFullscreen = DetectFullscreenState();
    m_rawFullscreenCached.store(m_isFullscreen, std::memory_order_release);
    m_winSummonedAtomic.store(false, std::memory_order_release);
    return m_hookForeground != nullptr;
}

void SystemEventMonitor::Shutdown() {
    if (m_debounceHwnd) {
        KillTimer(m_debounceHwnd, kTimerFsExitDebounce);
        DestroyWindow(m_debounceHwnd);
        m_debounceHwnd = nullptr;
    }
    if (m_hookKeyboard) {
        UnhookWindowsHookEx(m_hookKeyboard);
        m_hookKeyboard = nullptr;
    }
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
    if (hwnd) {
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == GetCurrentProcessId()) {
            return;
        }
    }
    if (s_instance) {
        s_instance->HandleWinEvent(event, hwnd, idObject, idChild);
    }
}

LRESULT CALLBACK SystemEventMonitor::LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && s_instance) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        if (kb && (kb->flags & LLKHF_INJECTED) == 0) {
            const bool isWinKey = (kb->vkCode == VK_LWIN || kb->vkCode == VK_RWIN);
            if (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN) {
                if (isWinKey) {
                    if (!s_instance->m_winKeyDown) {
                        s_instance->m_winKeyDown = true;
                        s_instance->m_winComboUsed = false;
                    }
                } else if (s_instance->m_winKeyDown) {
                    // Win+D / Win+E / Win+Tab 等组合键，绝不接管
                    s_instance->m_winComboUsed = true;
                }
            } else if (wParam == WM_KEYUP || wParam == WM_SYSKEYUP) {
                if (isWinKey) {
                    const bool pureTap = s_instance->m_winKeyDown && !s_instance->m_winComboUsed;
                    s_instance->m_winKeyDown = false;
                    s_instance->m_winComboUsed = false;

                    // 严格零阻塞：WH_KEYBOARD_LL 回调内绝不执行 DetectFullscreenState 等耗时查询，
                    // 仅读原子缓存并 PostMessage 交回主线程处理，彻底杜绝超 LowLevelHooksTimeout (300ms) 被系统静默脱钩
                    if (s_instance->m_rawFullscreenCached.load(std::memory_order_relaxed) ||
                        s_instance->m_winSummonedAtomic.load(std::memory_order_relaxed)) {
                        if (s_instance->m_debounceHwnd) {
                            PostMessageW(s_instance->m_debounceHwnd, kMsgWinSummonToggle, 0, 0);
                        }
                    } else if (pureTap && s_instance->m_callbacks.onWinKeyTap) {
                        if (s_instance->m_callbacks.onWinKeyTap()) {
                            // 发送无害掩码键 0xFF 阻止 Explorer 弹出原生开始菜单，但保留完整按键生命周期
                            INPUT mask[2]{};
                            mask[0].type = INPUT_KEYBOARD;
                            mask[0].ki.wVk = 0xFF;
                            mask[1].type = INPUT_KEYBOARD;
                            mask[1].ki.wVk = 0xFF;
                            mask[1].ki.dwFlags = KEYEVENTF_KEYUP;
                            SendInput(2, mask, sizeof(INPUT));
                        }
                    }
                }
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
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
        // 玩家点击切回游戏/全屏窗口时（超过 450ms 避开按 Win 键瞬间焦点抖动），自动取消 Win 键临时呼出并重新隐藏
        if (m_winSummoned && hwnd && (GetTickCount64() - m_winSummonedAtMs) > 450) {
            DWORD fgPid = 0;
            GetWindowThreadProcessId(hwnd, &fgPid);
            if (fgPid != GetCurrentProcessId() && !IsShellOrSystemWindow(hwnd) && !IsDesktopHostWindow(hwnd)) {
                m_winSummoned = false;
                m_winSummonedAtomic.store(false, std::memory_order_release);
            }
        }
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

void SystemEventMonitor::HoldWinSummon() {
    m_winSummoned = true;
    m_winSummonedAtomic.store(true, std::memory_order_release);
    m_winSummonedAtMs = GetTickCount64();
}

bool SystemEventMonitor::IsStartMenuOrSearchWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) {
        return false;
    }
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) == 0) {
        return false;
    }
    if (wcscmp(cls, L"Windows.UI.Core.CoreWindow") != 0 &&
        wcscmp(cls, L"XamlExplorerHostIslandWindow") != 0) {
        return false;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) {
        return false;
    }
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) {
        return false;
    }
    wchar_t path[MAX_PATH]{};
    DWORD sz = MAX_PATH;
    bool match = false;
    if (QueryFullProcessImageNameW(hProc, 0, path, &sz)) {
        std::wstring exe = std::filesystem::path(path).filename().wstring();
        std::transform(exe.begin(), exe.end(), exe.begin(), [](wchar_t c) {
            return static_cast<wchar_t>(std::towlower(c));
        });
        if (exe == L"startmenuexperiencehost.exe" ||
            exe == L"searchhost.exe" ||
            exe == L"searchapp.exe" ||
            exe == L"shellexperiencehost.exe") {
            match = true;
        }
    }
    CloseHandle(hProc);
    return match;
}

bool SystemEventMonitor::DismissStartMenuIfOpen() {
    HWND fg = GetForegroundWindow();
    if (!fg || !IsWindowVisible(fg) || !IsStartMenuOrSearchWindow(fg)) {
        return false;
    }
    // 600ms 同句柄冷却，彻底杜绝 1.6 秒内对同一开始菜单重复发送 4 次 VK_ESCAPE
    static HWND s_lastDismissedFg = nullptr;
    static ULONGLONG s_lastDismissMs = 0;
    const ULONGLONG now = GetTickCount64();
    if (fg == s_lastDismissedFg && (now - s_lastDismissMs) < 600) {
        return false;
    }
    s_lastDismissedFg = fg;
    s_lastDismissMs = now;

    INPUT esc[2]{};
    esc[0].type = INPUT_KEYBOARD;
    esc[0].ki.wVk = VK_ESCAPE;
    esc[1].type = INPUT_KEYBOARD;
    esc[1].ki.wVk = VK_ESCAPE;
    esc[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, esc, sizeof(INPUT));
    ClickAuditLog::Instance().Log("FS", "Dismissed StartMenu/Search fg=0x%p", static_cast<void*>(fg));
    return true;
}

LRESULT CALLBACK SystemEventMonitor::DebounceWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == kMsgWinSummonToggle && s_instance) {
        if (s_instance->DetectFullscreenState() || s_instance->m_winSummoned) {
            s_instance->m_winSummoned = !s_instance->m_winSummoned;
            s_instance->m_winSummonedAtomic.store(s_instance->m_winSummoned, std::memory_order_release);
            s_instance->m_winSummonedAtMs = s_instance->m_winSummoned ? GetTickCount64() : 0;
            ClickAuditLog::Instance().Log("FS", "WinKey summon toggled -> summoned=%d", s_instance->m_winSummoned ? 1 : 0);
            s_instance->ReevaluateFullscreen();
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerFsExitDebounce && s_instance) {
        KillTimer(hwnd, kTimerFsExitDebounce);
        const bool rawFullscreen = s_instance->DetectFullscreenState();
        s_instance->m_rawFullscreenCached.store(rawFullscreen, std::memory_order_release);
        const bool nowFullscreen = rawFullscreen && !s_instance->m_winSummoned;
        if (!nowFullscreen && s_instance->m_isFullscreen) {
            s_instance->ApplyFullscreenState(false, rawFullscreen);
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void SystemEventMonitor::ApplyFullscreenState(bool nowFullscreen, bool rawFullscreen) {
    m_rawFullscreenCached.store(rawFullscreen, std::memory_order_release);
    if (!rawFullscreen && m_winSummoned) {
        m_winSummoned = false;
        m_winSummonedAtomic.store(false, std::memory_order_release);
    }
    if (nowFullscreen == m_isFullscreen) {
        return;
    }
    m_isFullscreen = nowFullscreen;
    ClickAuditLog::Instance().Log("FS", "Fullscreen/Game hide state -> %d (raw=%d winSummoned=%d)",
                                  m_isFullscreen ? 1 : 0, rawFullscreen ? 1 : 0, m_winSummoned ? 1 : 0);
    if (m_callbacks.onFullscreenChanged) {
        m_callbacks.onFullscreenChanged(m_isFullscreen);
    }
}

void SystemEventMonitor::ReevaluateFullscreen() {
    // 1. 先检测是否处于全屏截图覆盖窗状态：绝不隐藏任何 UI（避免闪烁），仅通过 Z 序退让到截图窗下方
    HWND nowShot = DetectScreenshotOverlay();
    if (nowShot != m_screenshotOverlay) {
        m_screenshotOverlay = nowShot;
        if (m_callbacks.onScreenshotOverlayChanged) {
            m_callbacks.onScreenshotOverlayChanged(m_screenshotOverlay);
        }
    }
    if (m_screenshotOverlay != nullptr) {
        return; // 截图期间保持当前可见态，严禁触发 onFullscreenChanged(true) 导致 UI 闪烁消失
    }

    const bool rawFullscreen = DetectFullscreenState();
    const bool nowFullscreen = rawFullscreen && !m_winSummoned;
    if (!rawFullscreen && m_winSummoned) {
        // 仅在切回真实普通桌面应用时清除临时呼出标记；开始菜单/搜索/桌面期间保留，避免关闭开始菜单瞬间把状态栏吞回游戏隐藏态
        HWND fg = GetForegroundWindow();
        if (fg && !IsShellOrSystemWindow(fg) && !IsDesktopHostWindow(fg)) {
            m_winSummoned = false;
        }
    }
    if (nowFullscreen) {
        // 进入全屏/游戏：立即隐藏（0ms 延迟），并取消任何待执行的退出全屏防抖
        if (m_debounceHwnd) {
            KillTimer(m_debounceHwnd, kTimerFsExitDebounce);
        }
        ApplyFullscreenState(true, rawFullscreen);
    } else if (m_isFullscreen) {
        // 退出全屏/游戏：若是用户主动按 Win 键呼出则立即响应，否则经 180ms 防抖确认仍非全屏再恢复显示
        if (m_winSummoned || !m_debounceHwnd) {
            if (m_debounceHwnd) {
                KillTimer(m_debounceHwnd, kTimerFsExitDebounce);
            }
            ApplyFullscreenState(false, rawFullscreen);
        } else {
            SetTimer(m_debounceHwnd, kTimerFsExitDebounce, kFsExitDebounceMs, nullptr);
        }
    }
}

bool SystemEventMonitor::IsGameWindow(HWND hwnd, DWORD pid) {
    if (!hwnd || pid == 0) {
        return false;
    }

    // 1. 常见游戏引擎窗口类名（覆盖绝大多数 Unity / Unreal / Riot / Valve / SDL / GLFW 游戏，支持无边框与最大化窗口）
    wchar_t cls[128]{};
    if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) > 0) {
        if (wcscmp(cls, L"UnityWndClass") == 0 ||
            wcscmp(cls, L"UnrealWindow") == 0 ||
            wcscmp(cls, L"RiotWindowClass") == 0 ||
            wcscmp(cls, L"Valve001") == 0 ||
            wcscmp(cls, L"SDL_app") == 0 ||
            wcscmp(cls, L"GLFW30") == 0 ||
            wcscmp(cls, L"CryENGINE") == 0 ||
            wcscmp(cls, L"CrossFire") == 0 ||
            wcscmp(cls, L"LaunchUnrealUWindowsClient") == 0 ||
            wcscmp(cls, L"Direct3DWindowClass") == 0 ||
            wcsstr(cls, L"GameWindow") != nullptr) {
            return true;
        }
    }

    // 2. 窗口标题精准识别热门国服/PC 客户端游戏（如金铲铲之战 PC版等）
    wchar_t title[256]{};
    if (GetWindowTextW(hwnd, title, ARRAYSIZE(title)) > 0) {
        if (wcsstr(title, L"金铲铲之战") != nullptr ||
            wcsstr(title, L"英雄联盟") != nullptr ||
            wcsstr(title, L"无畏契约") != nullptr ||
            wcsstr(title, L"三角洲行动") != nullptr ||
            wcsstr(title, L"永劫无间") != nullptr ||
            wcsstr(title, L"原神") != nullptr ||
            wcsstr(title, L"崩坏：星穹铁道") != nullptr ||
            wcsstr(title, L"绝区零") != nullptr ||
            wcsstr(title, L"鸣潮") != nullptr ||
            wcsstr(title, L"黑神话：悟空") != nullptr) {
            return true;
        }
    }

    // 3. 进程路径与文件名识别（Steam / WeGame / Riot / Epic / 米哈游 / 库洛等游戏目录）
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) {
        return false;
    }
    wchar_t pathBuf[MAX_PATH]{};
    DWORD sz = MAX_PATH;
    bool isGame = false;
    if (QueryFullProcessImageNameW(hProc, 0, pathBuf, &sz)) {
        std::wstring fullLow(pathBuf, sz);
        std::transform(fullLow.begin(), fullLow.end(), fullLow.begin(), [](wchar_t c) {
            return static_cast<wchar_t>(std::towlower(c));
        });
        const std::wstring exeLow = std::filesystem::path(fullLow).filename().wstring();

        // 明确排除常见聊天/浏览器/办公软件
        const bool isNonGameApp =
            exeLow == L"chrome.exe" || exeLow == L"msedge.exe" || exeLow == L"firefox.exe" ||
            exeLow == L"wechat.exe" || exeLow == L"weixin.exe" || exeLow == L"qq.exe" ||
            exeLow == L"tim.exe" || exeLow == L"code.exe" || exeLow == L"explorer.exe" ||
            exeLow == L"wegame.exe" || exeLow == L"steam.exe" || exeLow == L"steamwebhelper.exe";

        if (!isNonGameApp) {
            if (fullLow.find(L"\\steamapps\\common\\") != std::wstring::npos ||
                fullLow.find(L"\\wegameapps\\") != std::wstring::npos ||
                fullLow.find(L"\\riot games\\") != std::wstring::npos ||
                fullLow.find(L"\\epic games\\") != std::wstring::npos ||
                fullLow.find(L"\\mihoyo\\") != std::wstring::npos ||
                fullLow.find(L"\\hoyoverse\\") != std::wstring::npos ||
                fullLow.find(L"\\kuro games\\") != std::wstring::npos ||
                exeLow == L"jk.exe" || exeLow.find(L"jcc") != std::wstring::npos ||
                exeLow == L"league of legends.exe" || exeLow.find(L"valorant") != std::wstring::npos ||
                exeLow == L"genshinimpact.exe" || exeLow == L"yuanshen.exe" ||
                exeLow == L"starrail.exe" || exeLow == L"zenlesszonezero.exe" ||
                exeLow == L"naraka.exe" || exeLow == L"cs2.exe" || exeLow == L"dota2.exe" ||
                exeLow == L"tslgame.exe" || exeLow.find(L"deltaforce") != std::wstring::npos ||
                exeLow.find(L"b1-win64") != std::wstring::npos || exeLow == L"r5apex.exe" ||
                exeLow == L"overwatch.exe" || exeLow == L"eldenring.exe" || exeLow == L"dnf.exe") {
                isGame = true;
            }
        }
    }
    CloseHandle(hProc);
    return isGame;
}

HWND SystemEventMonitor::DetectScreenshotOverlay() const {
    HWND fg = GetForegroundWindow();
    if (!fg || !IsWindowVisible(fg) || IsIconic(fg)) {
        return nullptr;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) {
        return nullptr;
    }
    if (IsDesktopHostWindow(fg) || IsShellOrSystemWindow(fg)) {
        return nullptr;
    }
    RECT rc{};
    if (!GetWindowRect(fg, &rc)) {
        return nullptr;
    }
    HMONITOR monitor = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(monitor, &mi)) {
        return nullptr;
    }
    const bool coversMonitor =
        rc.left <= mi.rcMonitor.left + 2 &&
        rc.top <= mi.rcMonitor.top + 2 &&
        rc.right >= mi.rcMonitor.right - 2 &&
        rc.bottom >= mi.rcMonitor.bottom - 2;
    if (!coversMonitor) {
        return nullptr;
    }
    const LONG_PTR exStyle = GetWindowLongPtrW(fg, GWL_EXSTYLE);
    if (IsScreenshotOrOverlayWindow(fg, pid) ||
        ((exStyle & WS_EX_TOPMOST) != 0 && (exStyle & (WS_EX_LAYERED | WS_EX_TOOLWINDOW)) != 0)) {
        return fg;
    }
    return nullptr;
}

bool SystemEventMonitor::DetectFullscreenState() const {
    HWND fg = GetForegroundWindow();
    if (!fg || !IsWindowVisible(fg) || IsIconic(fg)) {
        return false;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == GetCurrentProcessId()) {
        return false;
    }

    // 关键：先判定开始菜单/搜索/桌面/截图浮层，避免全屏游戏/浏览器下按 Win 键时
    // SHQueryUserNotificationState 仍返回 QUNS_RUNNING_D3D_FULL_SCREEN 导致状态栏呼不出！
    if (IsDesktopHostWindow(fg) || IsShellOrSystemWindow(fg) || IsScreenshotOrOverlayWindow(fg, pid) ||
        DetectScreenshotOverlay() != nullptr) {
        return false;
    }

    // 仅将独占 D3D 全屏视为全屏游戏；严禁把 QUNS_BUSY 判为全屏（Win+Shift+S / 微信截图 / 录屏覆盖层会触发 QUNS_BUSY 导致整个程序消失）
    QUERY_USER_NOTIFICATION_STATE state = QUNS_ACCEPTS_NOTIFICATIONS;
    if (SUCCEEDED(SHQueryUserNotificationState(&state))) {
        if (state == QUNS_RUNNING_D3D_FULL_SCREEN) {
            return true;
        }
    }

    // 游戏模式自动识别：无论独占全屏、无边框还是窗口最大化（如金铲铲之战 PC 版），一律自动隐藏浮层
    if (IsGameWindow(fg, pid)) {
        return true;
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

    const bool coversMonitor =
        rc.left <= mi.rcMonitor.left + 2 &&
        rc.top <= mi.rcMonitor.top + 2 &&
        rc.right >= mi.rcMonitor.right - 2 &&
        rc.bottom >= mi.rcMonitor.bottom - 2;

    if (!coversMonitor) {
        return false;
    }

    // 无边框全屏窗口通常不具备完整标题栏样式或属于 Popup；
    // 严格排除最大化窗口及带 WS_THICKFRAME / WS_MINIMIZEBOX / WS_MAXIMIZEBOX 的现代自绘标题栏应用（如 IDE/浏览器）
    LONG_PTR style = GetWindowLongPtrW(fg, GWL_STYLE);
    if (IsZoomed(fg) || (style & WS_MAXIMIZE) != 0) {
        return false;
    }
    if ((style & (WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX)) != 0) {
        return false;
    }
    const bool hasCaption = (style & WS_CAPTION) == WS_CAPTION;
    const bool isFs = !hasCaption;
    if (isFs) {
        wchar_t cls[64]{};
        GetClassNameW(fg, cls, ARRAYSIZE(cls));
        ClickAuditLog::Instance().Log("FS", "Fullscreen detected hwnd=0x%p style=0x%08llX",
                                      static_cast<void*>(fg), static_cast<unsigned long long>(style));
    }
    return isFs;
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
