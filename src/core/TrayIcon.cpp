#include "core/TrayIcon.h"
#include "core/DesktopHelper.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace lg {

namespace {
constexpr UINT kMenuIdToggleDesktopIcons = 40001;
constexpr UINT kMenuIdToggleAutoStart = 40002;
constexpr UINT kMenuIdExit = 40003;
constexpr UINT kMenuIdToggleClockWidget = 40004;
constexpr UINT kMenuIdToggleMusicWidget = 40005;
constexpr UINT kMenuIdOpenControlCenter = 40007;
constexpr UINT kMenuIdOpenLauncher = 40008;
constexpr UINT kMenuIdOpenSettings = 40009;
constexpr UINT kMenuIdToggleTaskbarHidden = 40010;
constexpr UINT kMenuIdForceRestoreTaskbar = 40011;
constexpr UINT kMenuIdToggleStatusBar = 40012;
} // namespace

TrayIcon::~TrayIcon() {
    Shutdown();
}

HICON TrayIcon::CreateGlassOrbIcon() {
    constexpr int size = 32;
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = size;
    bi.bV5Height = -size; // top-down
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    void* bits = nullptr;
    HDC hdc = GetDC(nullptr);
    HBITMAP hColor = CreateDIBSection(hdc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, hdc);

    if (!hColor || !bits) {
        if (hColor) {
            DeleteObject(hColor);
        }
        return CopyIcon(LoadIconW(nullptr, IDI_APPLICATION));
    }

    auto* pixels = static_cast<uint32_t*>(bits);
    constexpr float cx = (size - 1) * 0.5f;
    constexpr float cy = (size - 1) * 0.5f;
    constexpr float radius = 13.5f;

    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            float dx = static_cast<float>(x) - cx;
            float dy = static_cast<float>(y) - cy;
            float dist = std::sqrt(dx * dx + dy * dy);
            float alpha = std::clamp(radius + 0.8f - dist, 0.0f, 1.0f);

            if (alpha <= 0.0f) {
                pixels[y * size + x] = 0;
                continue;
            }

            float t = std::clamp((dy + radius) / (2.0f * radius), 0.0f, 1.0f);
            float r = 120.0f + (1.0f - t) * 95.0f;
            float g = 185.0f + (1.0f - t) * 55.0f;
            float b = 245.0f + (1.0f - t) * 10.0f;

            // 左上液态高光点
            float hx = dx + 4.5f;
            float hy = dy + 4.5f;
            float highlight = std::exp(-(hx * hx + hy * hy) / 26.0f) * 140.0f;
            // 玻璃边缘亮环
            float rim = std::exp(-std::pow(dist - (radius - 1.1f), 2.0f) / 1.3f) * 120.0f;

            uint32_t a8 = static_cast<uint32_t>(std::clamp(alpha * 240.0f, 0.0f, 255.0f));
            uint32_t r8 = static_cast<uint32_t>(std::clamp(r + highlight + rim, 0.0f, 255.0f));
            uint32_t g8 = static_cast<uint32_t>(std::clamp(g + highlight + rim, 0.0f, 255.0f));
            uint32_t b8 = static_cast<uint32_t>(std::clamp(b + highlight + rim, 0.0f, 255.0f));

            pixels[y * size + x] = (a8 << 24) | (r8 << 16) | (g8 << 8) | b8;
        }
    }

    HBITMAP hMask = CreateBitmap(size, size, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmColor = hColor;
    ii.hbmMask = hMask;
    HICON hIcon = CreateIconIndirect(&ii);

    DeleteObject(hMask);
    DeleteObject(hColor);
    return hIcon;
}

bool TrayIcon::Initialize(HWND hostHwnd, Callbacks callbacks) {
    m_hostHwnd = hostHwnd;
    m_callbacks = std::move(callbacks);
    // 优先使用嵌入的 Vellum 多分辨率高清棱镜图标（16/24/32px 自适应 DPI），缺失时回退程序化玻璃球
    m_icon = static_cast<HICON>(LoadImageW(
        GetModuleHandleW(nullptr),
        MAKEINTRESOURCEW(101),
        IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON),
        GetSystemMetrics(SM_CYSMICON),
        LR_DEFAULTCOLOR));
    if (!m_icon) {
        m_icon = CreateGlassOrbIcon();
    }

    m_nid = {};
    m_nid.cbSize = sizeof(m_nid);
    m_nid.hWnd = m_hostHwnd;
    m_nid.uID = 1;
    m_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    m_nid.uCallbackMessage = kTrayCallbackMsg;
    m_nid.hIcon = m_icon;
    wcsncpy_s(m_nid.szTip, L"Vellum · 琉光液态玻璃桌面", _TRUNCATE);

    m_added = Shell_NotifyIconW(NIM_ADD, &m_nid) != FALSE;
    return m_added;
}

void TrayIcon::Shutdown() {
    if (m_added) {
        Shell_NotifyIconW(NIM_DELETE, &m_nid);
        m_added = false;
    }
    if (m_icon) {
        DestroyIcon(m_icon);
        m_icon = nullptr;
    }
}

void TrayIcon::HandleMessage(LPARAM lParam) {
    if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
        ShowContextMenu();
    } else if (lParam == WM_LBUTTONDBLCLK) {
        if (m_callbacks.onOpenSettings) {
            m_callbacks.onOpenSettings();
        }
    }
}

void TrayIcon::ShowContextMenu() {
    HMENU hMenu = CreatePopupMenu();
    if (!hMenu) {
        return;
    }

    bool statusBarEnabled = m_callbacks.isStatusBarEnabled ? m_callbacks.isStatusBarEnabled() : false;
    bool clockEnabled = m_callbacks.isClockWidgetEnabled ? m_callbacks.isClockWidgetEnabled() : false;
    bool musicEnabled = m_callbacks.isMusicWidgetEnabled ? m_callbacks.isMusicWidgetEnabled() : false;
    bool iconsVisible = DesktopHelper::AreDesktopIconsVisible();
    bool taskbarHidden = m_callbacks.isTaskbarHidden ? m_callbacks.isTaskbarHidden() : DesktopHelper::IsSystemTaskbarHidden();
    bool autoStart = DesktopHelper::IsAutoStartEnabled();

    AppendMenuW(hMenu, MF_STRING, kMenuIdOpenLauncher, L"全屏启动台 / 搜索 (Alt+Space)");
    AppendMenuW(hMenu, MF_STRING, kMenuIdOpenControlCenter, L"快捷控制中心");
    AppendMenuW(hMenu, MF_STRING, kMenuIdOpenSettings, L"设置中心...");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(
        hMenu,
        MF_STRING | (statusBarEnabled ? MF_CHECKED : MF_UNCHECKED),
        kMenuIdToggleStatusBar,
        L"系统任务栏液态玻璃");

    AppendMenuW(
        hMenu,
        MF_STRING | (clockEnabled ? MF_CHECKED : MF_UNCHECKED),
        kMenuIdToggleClockWidget,
        L"时钟小组件");

    AppendMenuW(
        hMenu,
        MF_STRING | (musicEnabled ? MF_CHECKED : MF_UNCHECKED),
        kMenuIdToggleMusicWidget,
        L"音乐小组件");

    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(
        hMenu,
        MF_STRING,
        kMenuIdToggleDesktopIcons,
        iconsVisible ? L"隐藏桌面图标" : L"显示桌面图标");

    AppendMenuW(
        hMenu,
        MF_STRING | (taskbarHidden ? MF_CHECKED : MF_UNCHECKED),
        kMenuIdToggleTaskbarHidden,
        L"隐藏系统任务栏");

    AppendMenuW(
        hMenu,
        MF_STRING,
        kMenuIdForceRestoreTaskbar,
        L"强制恢复系统任务栏");

    AppendMenuW(
        hMenu,
        MF_STRING | (autoStart ? MF_CHECKED : MF_UNCHECKED),
        kMenuIdToggleAutoStart,
        L"开机自启");

    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, kMenuIdExit, L"退出 琉光 (Vellum)");

    POINT pt{};
    GetCursorPos(&pt);

    SetForegroundWindow(m_hostHwnd);
    UINT cmd = TrackPopupMenuEx(
        hMenu,
        TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
        pt.x,
        pt.y,
        m_hostHwnd,
        nullptr);
    PostMessageW(m_hostHwnd, WM_NULL, 0, 0);

    DestroyMenu(hMenu);

    switch (cmd) {
    case kMenuIdOpenSettings:
        if (m_callbacks.onOpenSettings) {
            m_callbacks.onOpenSettings();
        }
        break;
    case kMenuIdOpenLauncher:
        if (m_callbacks.onOpenLauncher) {
            m_callbacks.onOpenLauncher();
        }
        break;
    case kMenuIdOpenControlCenter:
        if (m_callbacks.onOpenControlCenter) {
            m_callbacks.onOpenControlCenter();
        }
        break;
    case kMenuIdToggleStatusBar:
        if (m_callbacks.onToggleStatusBar) {
            m_callbacks.onToggleStatusBar();
        }
        break;
    case kMenuIdToggleClockWidget:
        if (m_callbacks.onToggleClockWidget) {
            m_callbacks.onToggleClockWidget();
        }
        break;
    case kMenuIdToggleMusicWidget:
        if (m_callbacks.onToggleMusicWidget) {
            m_callbacks.onToggleMusicWidget();
        }
        break;
    case kMenuIdToggleDesktopIcons:
        if (m_callbacks.onToggleDesktopIcons) {
            m_callbacks.onToggleDesktopIcons();
        }
        break;
    case kMenuIdToggleTaskbarHidden:
        if (m_callbacks.onToggleTaskbarHidden) {
            m_callbacks.onToggleTaskbarHidden();
        }
        break;
    case kMenuIdForceRestoreTaskbar:
        if (m_callbacks.onForceRestoreTaskbar) {
            m_callbacks.onForceRestoreTaskbar();
        }
        break;
    case kMenuIdToggleAutoStart:
        if (m_callbacks.onToggleAutoStart) {
            m_callbacks.onToggleAutoStart();
        }
        break;
    case kMenuIdExit:
        if (m_callbacks.onExit) {
            m_callbacks.onExit();
        }
        break;
    default:
        break;
    }
}

} // namespace lg
