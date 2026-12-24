#include "modules/dock/DockGenie.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdarg>
#include <thread>

namespace lg {

namespace {
constexpr wchar_t kGenieClassName[] = L"LiquidGlassDockGenie";
constexpr UINT_PTR kGenieTimer = 0x6B01;
constexpr UINT_PTR kPollTimer = 0x6B02;
constexpr UINT kPollIntervalMs = 500;
constexpr int kGenieFps = 60;
constexpr int kBandCount = 18;      // 逐带切片数量，越高越平滑
constexpr float kFadeStart = 0.80f; // 进度超过此值开始整体淡出

// 调试开关：改为 1 可在 %TEMP%\lg_genie.log 查看最小化事件与抓帧过程
#define GENIE_DEBUG_LOG 0

void GenieLog(const char* fmt, ...) {
#if GENIE_DEBUG_LOG
    wchar_t path[MAX_PATH]{};
    if (!GetTempPathW(MAX_PATH, path)) {
        return;
    }
    wcscat_s(path, L"lg_genie.log");
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"a") != 0 || !f) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
#else
    (void)fmt;
#endif
}

LRESULT CALLBACK GenieWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* self = reinterpret_cast<DockGenie*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_TIMER:
        if (wParam == kGenieTimer && self) {
            self->RenderFrame();
        } else if (wParam == kPollTimer && self) {
            self->PollForeground();
        }
        return 0;
    case WM_ERASEBKGND:
        return 1;
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

inline float EaseInOut(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

inline float EaseOut(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    const float inv = 1.0f - t;
    return 1.0f - inv * inv * inv;
}
} // namespace

void DockGenie::Init(TargetProvider provider) {
    m_targetProvider = std::move(provider);
    QueryPerformanceFrequency(&m_freq);
    SetPropW(GetDesktopWindow(), L"LiquidGlassGenie", this);

    // 监听最小化开始：EVENT_SYSTEM_MINIMIZESTART
    m_hook = SetWinEventHook(
        EVENT_SYSTEM_MINIMIZESTART,
        EVENT_SYSTEM_MINIMIZESTART,
        nullptr,
        &DockGenie::WinEventProc,
        0,
        0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

    // 前台切换时预抓帧：最小化事件到达时窗口已经缩小，抓不到原貌
    // 前台切换事件投递延迟严重（到达时窗口已最小化），改用定时轮询抓帧
    HINSTANCE hinst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &GenieWndProc;
    wc.hInstance = hinst;
    wc.lpszClassName = kGenieClassName;
    RegisterClassExW(&wc);
    m_pollHwnd = CreateWindowExW(0, kGenieClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, hinst, nullptr);
    if (m_pollHwnd) {
        SetWindowLongPtrW(m_pollHwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        SetTimer(m_pollHwnd, kPollTimer, kPollIntervalMs, nullptr);
    }
    GenieLog("Init: hook=%p pollHwnd=%p", static_cast<void*>(m_hook), static_cast<void*>(m_pollHwnd));
}

void DockGenie::Shutdown() {
    m_shuttingDown.store(true, std::memory_order_release);
    RemovePropW(GetDesktopWindow(), L"LiquidGlassGenie");
    if (m_pollHwnd) {
        KillTimer(m_pollHwnd, kPollTimer);
        DestroyWindow(m_pollHwnd);
        m_pollHwnd = nullptr;
    }
    for (int i = 0; i < 40 && m_captureInFlight.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (m_fgHook) {
        UnhookWinEvent(m_fgHook);
        m_fgHook = nullptr;
    }
    if (m_hook) {
        UnhookWinEvent(m_hook);
        m_hook = nullptr;
    }
    StopAnimation();
    if (m_srcDc) {
        DeleteDC(m_srcDc);
        m_srcDc = nullptr;
    }
    if (m_srcBitmap) {
        DeleteObject(m_srcBitmap);
        m_srcBitmap = nullptr;
    }
    if (m_canvasDc) {
        DeleteDC(m_canvasDc);
        m_canvasDc = nullptr;
    }
    if (m_canvasBitmap) {
        DeleteObject(m_canvasBitmap);
        m_canvasBitmap = nullptr;
    }
    if (m_alphaDc) {
        DeleteDC(m_alphaDc);
        m_alphaDc = nullptr;
    }
    if (m_alphaBitmap) {
        DeleteObject(m_alphaBitmap);
        m_alphaBitmap = nullptr;
    }
    if (m_layeredHwnd) {
        DestroyWindow(m_layeredHwnd);
        m_layeredHwnd = nullptr;
    }
}

void CALLBACK DockGenie::WinEventProc(
    HWINEVENTHOOK /*hook*/, DWORD event, HWND hwnd, LONG idObject, LONG /*idChild*/, DWORD /*threadId*/, DWORD /*ms*/) {
    if (!hwnd || idObject != OBJID_WINDOW) {
        return;
    }
    DockGenie* self = reinterpret_cast<DockGenie*>(GetPropW(GetDesktopWindow(), L"LiquidGlassGenie"));
    if (!self) {
        return;
    }
    if (event == EVENT_SYSTEM_MINIMIZESTART) {
        self->OnMinimizeEvent(hwnd);
    }
}

void DockGenie::PollForeground() {
    if (m_active || !m_targetProvider) {
        return;
    }
    // 抓帧冷却：同一窗口 3 秒内不重复 PrintWindow
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (m_freq.QuadPart > 0 && m_lastPollTick.QuadPart > 0) {
        const double elapsed = static_cast<double>(now.QuadPart - m_lastPollTick.QuadPart) / static_cast<double>(m_freq.QuadPart);
        if (elapsed < 0.5) {
            return;
        }
    }
    m_lastPollTick = now;

    HWND fg = GetForegroundWindow();
    if (!fg || fg == m_cacheHwnd || fg == m_layeredHwnd || fg == m_pollHwnd) {
        return;
    }
    // 桌面 / 任务栏 / 系统外壳窗口绝不能抓帧：PrintWindow 会强制它们同步重绘，直接卡死桌面右键
    wchar_t cls[64]{};
    GetClassNameW(fg, cls, 63);
    static const wchar_t* kBlocked[] = {
        L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd",
        L"NotifyIconOverflowWindow", L"Windows.UI.Core.CoreWindow",
        L"ApplicationFrameWindow", L"Shell_InputSwitchTopLevelWindow",
        L"LiquidGlassDockOverlay", L"LiquidGlassIslandOverlay", L"LiquidGlassTaskbarGlassBg",
        L"LiquidGlassDockGenie", L"LiquidGlassWidgetOverlay", L"LiquidGlassHostWindow",
        L"UnityWndClass", L"UnrealWindow", L"RiotWindowClass", L"Valve001", L"SDL_app", L"GLFW30"
    };
    for (const wchar_t* blocked : kBlocked) {
        if (wcscmp(cls, blocked) == 0) {
            return;
        }
    }
    const LONG style = GetWindowLongW(fg, GWL_STYLE);
    if (!(style & WS_VISIBLE) || (style & WS_MINIMIZE)) {
        return;
    }
    if (GetWindow(fg, GW_OWNER) != nullptr) {
        return;
    }
    wchar_t title[8]{};
    if (GetWindowTextW(fg, title, 2) == 0) {
        return;
    }
    // 彻底剥离 PrintWindow 到后台线程，消除 WM_TIMER 344~438ms 主线程阻塞
    if (m_shuttingDown.load(std::memory_order_acquire) ||
        m_captureInFlight.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    m_cacheHwnd = fg;
    std::thread([this, fg]() {
        struct Guard {
            std::atomic<bool>& flag;
            ~Guard() { flag.store(false, std::memory_order_release); }
        } guard{ m_captureInFlight };

        if (m_shuttingDown.load(std::memory_order_acquire) || !IsWindow(fg) || IsIconic(fg)) {
            return;
        }
        RECT wr{};
        if (!GetWindowRect(fg, &wr)) return;
        const int w = wr.right - wr.left;
        const int h = wr.bottom - wr.top;
        if (w <= 100 || h <= 60 || w > 4096 || h > 4096) return;

        constexpr int kMaxCaptureW = 720;
        const int outW = (w > kMaxCaptureW) ? kMaxCaptureW : w;
        const int outH = (w > kMaxCaptureW) ? std::max(1, static_cast<int>(std::lround(static_cast<double>(h) * kMaxCaptureW / w))) : h;

        BITMAPINFO fullBi{};
        fullBi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        fullBi.bmiHeader.biWidth = w;
        fullBi.bmiHeader.biHeight = -h;
        fullBi.bmiHeader.biPlanes = 1;
        fullBi.bmiHeader.biBitCount = 32;
        fullBi.bmiHeader.biCompression = BI_RGB;

        BITMAPINFO outBi = fullBi;
        outBi.bmiHeader.biWidth = outW;
        outBi.bmiHeader.biHeight = -outH;

        void* fullBits = nullptr;
        void* outBits = nullptr;
        HDC screenDc = GetDC(nullptr);
        HBITMAP fullBmp = CreateDIBSection(screenDc, &fullBi, DIB_RGB_COLORS, &fullBits, nullptr, 0);
        HBITMAP outBmp = CreateDIBSection(screenDc, &outBi, DIB_RGB_COLORS, &outBits, nullptr, 0);
        HDC fullDc = fullBmp ? CreateCompatibleDC(screenDc) : nullptr;
        HDC outDc = outBmp ? CreateCompatibleDC(screenDc) : nullptr;
        ReleaseDC(nullptr, screenDc);

        bool ok = false;
        std::vector<uint32_t> pixels;
        if (fullBmp && outBmp && fullDc && outDc && outBits) {
            HGDIOBJ fullOld = SelectObject(fullDc, fullBmp);
            ok = PrintWindow(fg, fullDc, PW_RENDERFULLCONTENT) != FALSE;
            if (!ok) {
                ok = PrintWindow(fg, fullDc, 0) != FALSE;
            }
            if (ok) {
                SetStretchBltMode(outDc, HALFTONE);
                SetBrushOrgEx(outDc, 0, 0, nullptr);
                HGDIOBJ outOld = SelectObject(outDc, outBmp);
                StretchBlt(outDc, 0, 0, outW, outH, fullDc, 0, 0, w, h, SRCCOPY);
                SelectObject(outDc, outOld);
                const size_t total = static_cast<size_t>(outW) * static_cast<size_t>(outH);
                pixels.resize(total);
                const auto* srcPx = static_cast<const uint32_t*>(outBits);
                for (size_t i = 0; i < total; ++i) {
                    pixels[i] = srcPx[i] | 0xFF000000u;
                }
            }
            SelectObject(fullDc, fullOld);
        }
        if (outDc) DeleteDC(outDc);
        if (fullDc) DeleteDC(fullDc);
        if (outBmp) DeleteObject(outBmp);
        if (fullBmp) DeleteObject(fullBmp);

        if (ok && !pixels.empty() && !m_shuttingDown.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lk(m_cacheMutex);
            m_bgHwnd = fg;
            m_bgW = outW;
            m_bgH = outH;
            m_bgRect = wr;
            m_bgPixels = std::move(pixels);
        }
    }).detach();
}

bool DockGenie::BuildSrcFromCache(HWND hwnd) {
    int outW = 0, outH = 0;
    RECT wr{};
    std::vector<uint32_t> pixels;
    {
        std::unique_lock<std::mutex> lk(m_cacheMutex, std::try_to_lock);
        if (!lk.owns_lock() || m_bgHwnd != hwnd || m_bgW < 100 || m_bgH <= 0 || m_bgPixels.empty()) {
            return false;
        }
        outW = m_bgW;
        outH = m_bgH;
        wr = m_bgRect;
        pixels = m_bgPixels;
    }
    if (m_srcDc) { DeleteDC(m_srcDc); m_srcDc = nullptr; }
    if (m_srcBitmap) { DeleteObject(m_srcBitmap); m_srcBitmap = nullptr; }

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = outW;
    bi.bmiHeader.biHeight = -outH;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC screenDc = GetDC(nullptr);
    m_srcBitmap = CreateDIBSection(screenDc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    m_srcDc = m_srcBitmap ? CreateCompatibleDC(screenDc) : nullptr;
    ReleaseDC(nullptr, screenDc);
    if (!m_srcBitmap || !m_srcDc || !bits) {
        if (m_srcDc) { DeleteDC(m_srcDc); m_srcDc = nullptr; }
        if (m_srcBitmap) { DeleteObject(m_srcBitmap); m_srcBitmap = nullptr; }
        return false;
    }
    std::memcpy(bits, pixels.data(), pixels.size() * sizeof(uint32_t));
    SelectObject(m_srcDc, m_srcBitmap);
    m_srcW = outW;
    m_srcH = outH;
    m_fromRect = wr;
    return true;
}

bool DockGenie::CaptureWindow(HWND hwnd) {
    RECT wr{};
    if (!GetWindowRect(hwnd, &wr)) {
        return false;
    }
    const int w = wr.right - wr.left;
    const int h = wr.bottom - wr.top;
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) {
        return false;
    }
    // 桌面/外壳窗口一律不抓：PrintWindow 会强制其同步重绘并卡住资源管理器
    wchar_t cls[64]{};
    GetClassNameW(hwnd, cls, 63);
    static const wchar_t* kBlocked[] = {
        L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd",
        L"NotifyIconOverflowWindow", L"Windows.UI.Core.CoreWindow",
        L"Shell_InputSwitchTopLevelWindow", L"MultitaskingViewFrame"
    };
    for (const wchar_t* blocked : kBlocked) {
        if (wcscmp(cls, blocked) == 0) {
            return false;
        }
    }
    // 动画期间的目标宽度只有几十像素，抓帧纹理按 720 宽封顶即可，常驻内存从 ~10MB 降到 ~2MB
    constexpr int kMaxCaptureW = 720;
    const int outW = (w > kMaxCaptureW) ? kMaxCaptureW : w;
    const int outH = (w > kMaxCaptureW) ? std::max(1, static_cast<int>(std::lround(static_cast<double>(h) * kMaxCaptureW / w))) : h;

    if (m_srcDc) {
        DeleteDC(m_srcDc);
        m_srcDc = nullptr;
    }
    if (m_srcBitmap) {
        DeleteObject(m_srcBitmap);
        m_srcBitmap = nullptr;
    }

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = outW;
    bi.bmiHeader.biHeight = -outH;   // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC screenDc = GetDC(nullptr);
    m_srcBitmap = CreateDIBSection(screenDc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!m_srcBitmap) {
        ReleaseDC(nullptr, screenDc);
        return false;
    }
    m_srcDc = CreateCompatibleDC(screenDc);
    if (!m_srcDc) {
        ReleaseDC(nullptr, screenDc);
        return false;
    }

    // 全尺寸原图只作一次性中转，抓完立刻释放
    BITMAPINFO fullBi = bi;
    fullBi.bmiHeader.biWidth = w;
    fullBi.bmiHeader.biHeight = -h;
    void* fullBits = nullptr;
    HBITMAP fullBmp = CreateDIBSection(screenDc, &fullBi, DIB_RGB_COLORS, &fullBits, nullptr, 0);
    ReleaseDC(nullptr, screenDc);
    if (!fullBmp) {
        DeleteDC(m_srcDc);
        m_srcDc = nullptr;
        DeleteObject(m_srcBitmap);
        m_srcBitmap = nullptr;
        return false;
    }

    HDC fullDc = CreateCompatibleDC(nullptr);
    HGDIOBJ fullOld = SelectObject(fullDc, fullBmp);
    bool ok = PrintWindow(hwnd, fullDc, PW_RENDERFULLCONTENT) != FALSE;
    if (!ok) {
        ok = PrintWindow(hwnd, fullDc, 0) != FALSE;
    }

    if (ok) {
        SetStretchBltMode(m_srcDc, HALFTONE);
        SetBrushOrgEx(m_srcDc, 0, 0, nullptr);
        HGDIOBJ dstOld = SelectObject(m_srcDc, m_srcBitmap);
        StretchBlt(m_srcDc, 0, 0, outW, outH, fullDc, 0, 0, w, h, SRCCOPY);
        SelectObject(m_srcDc, dstOld);
    }

    SelectObject(fullDc, fullOld);
    DeleteDC(fullDc);
    DeleteObject(fullBmp);

    if (!ok) {
        // 抓不到就放弃，让系统默认动画接管
        DeleteDC(m_srcDc);
        m_srcDc = nullptr;
        DeleteObject(m_srcBitmap);
        m_srcBitmap = nullptr;
        return false;
    }

    // PrintWindow 不写 alpha，分层窗口需要不透明像素
    if (bits) {
        auto* px = static_cast<uint32_t*>(bits);
        const size_t total = static_cast<size_t>(outW) * static_cast<size_t>(outH);
        for (size_t i = 0; i < total; ++i) {
            px[i] |= 0xFF000000u;
        }
    }

    m_srcW = outW;
    m_srcH = outH;
    m_fromRect = wr;
    return true;
}

void DockGenie::EnsureLayeredWindow(int width, int height) {
    if (!m_layeredHwnd) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &GenieWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kGenieClassName;
        RegisterClassExW(&wc);
        m_layeredHwnd = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
            kGenieClassName,
            L"LiquidGlassGenie",
            WS_POPUP,
            0, 0, width, height,
            nullptr, nullptr, wc.hInstance, nullptr);
        if (!m_layeredHwnd) {
            return;
        }
        GenieLog("  layered window created %p", static_cast<void*>(m_layeredHwnd));
        SetWindowLongPtrW(m_layeredHwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    }
    if (width == m_layerW && height == m_layerH && m_canvasDc) {
        // 复用已有画布，但上次动画结束时窗口是隐藏的，必须重新显示
        SetWindowPos(m_layeredHwnd, HWND_TOPMOST, 0, 0, width, height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        return;
    }
    m_layerW = width;
    m_layerH = height;

    if (m_canvasDc) {
        DeleteDC(m_canvasDc);
        m_canvasDc = nullptr;
    }
    if (m_canvasBitmap) {
        DeleteObject(m_canvasBitmap);
        m_canvasBitmap = nullptr;
    }

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = width;
    bi.bmiHeader.biHeight = -height;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    HDC screenDc = GetDC(nullptr);
    m_canvasBitmap = CreateDIBSection(screenDc, &bi, DIB_RGB_COLORS, &m_canvasBits, nullptr, 0);
    m_canvasDc = CreateCompatibleDC(screenDc);
    ReleaseDC(nullptr, screenDc);
    if (m_canvasBitmap && m_canvasDc) {
        SelectObject(m_canvasDc, m_canvasBitmap);
        SetBkMode(m_canvasDc, TRANSPARENT);
    }
    SetWindowPos(m_layeredHwnd, HWND_TOPMOST, 0, 0, width, height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void DockGenie::OnMinimizeEvent(HWND hwnd) {
    GenieLog("OnMinimize hwnd=%p provider=%d", static_cast<void*>(hwnd), m_targetProvider ? 1 : 0);
    if (!m_targetProvider) {
        return;
    }
    const LONG style = GetWindowLongW(hwnd, GWL_STYLE);
    if (!(style & WS_VISIBLE)) {
        GenieLog("  skip: not WS_VISIBLE");
        return;
    }
    if (GetWindow(hwnd, GW_OWNER) != nullptr) {
        GenieLog("  skip: has owner");
        return;
    }
    wchar_t title[8]{};
    if (GetWindowTextW(hwnd, title, 2) == 0) {
        GenieLog("  skip: no title");
        return;
    }
    POINT target = m_targetProvider(hwnd);
    GenieLog("  target=%ld,%ld", target.x, target.y);
    if (target.x == 0 && target.y == 0) {
        return;
    }
    // 仅使用后台线程已抓好的帧缓存（< 0.5ms），严禁在 UI 线程同步调用 PrintWindow
    if (!BuildSrcFromCache(hwnd)) {
        GenieLog("  skip: no async cached frame");
        return;
    }
    GenieLog("  playing %dx%d", m_srcW, m_srcH);
    m_cacheHwnd = nullptr;
    m_toPoint = target;
    StartAnimation(m_fromRect, target);
}

void DockGenie::StartAnimation(RECT fromRect, POINT toPoint) {
    if (!m_srcDc || m_srcW <= 0 || m_srcH <= 0) {
        return;
    }
    m_fromRect = fromRect;
    m_toPoint = toPoint;
    m_progress = 0.0f;
    m_active = true;
    QueryPerformanceCounter(&m_lastTick);

    const int screenW = GetSystemMetrics(SM_CXSCREEN);
    const int screenH = GetSystemMetrics(SM_CYSCREEN);
    GenieLog("  screen %dx%d", screenW, screenH);
    EnsureLayeredWindow(screenW, screenH);
    if (!m_layeredHwnd) {
        GenieLog("  layered window FAILED, err=%lu", GetLastError());
        m_active = false;
        return;
    }
    SetTimer(m_layeredHwnd, kGenieTimer, static_cast<UINT>(1000 / kGenieFps), nullptr);
    ShowWindow(m_layeredHwnd, SW_SHOWNOACTIVATE);
    RenderFrame();
    GenieLog("  first frame done, active=%d", m_active ? 1 : 0);
}

void DockGenie::StopAnimation() {
    if (m_active) {
        GenieLog("animation done, frames=%d progress=%.2f", m_frameCount, m_progress);
    }
    m_active = false;
    m_frameCount = 0;
    if (m_layeredHwnd) {
        KillTimer(m_layeredHwnd, kGenieTimer);
        ShowWindow(m_layeredHwnd, SW_HIDE);
        // 全屏 32 位画布常驻约 7MB，动画结束后立刻缩到 1x1 释放掉，
        // 抓帧位图也一并释放；下次 MinimizeStart 时按需重建。
        EnsureLayeredWindow(1, 1);
        if (m_srcDc) {
            DeleteDC(m_srcDc);
            m_srcDc = nullptr;
        }
        if (m_srcBitmap) {
            DeleteObject(m_srcBitmap);
            m_srcBitmap = nullptr;
        }
        m_srcW = 0;
        m_srcH = 0;
        m_cacheHwnd = nullptr;
    }
}

void DockGenie::RenderFrame() {
    if (!m_active || !m_canvasDc || !m_srcDc || !m_layeredHwnd) {
        return;
    }
    const float p = std::clamp(m_progress, 0.0f, 1.0f);
    const float e = EaseInOut(p);
    ++m_frameCount;

    // 脏区：动画期间固定为「源窗口 ∪ 目标点」的包围盒，避免每帧全屏清零与全屏上传
    RECT dirty{};
    dirty.left = std::min(m_fromRect.left, m_toPoint.x) - 48;
    dirty.top = std::min(m_fromRect.top, m_toPoint.y) - 48;
    dirty.right = std::max(m_fromRect.right, m_toPoint.x) + 48;
    dirty.bottom = std::max(m_fromRect.bottom, m_toPoint.y) + 48;
    dirty.left = std::clamp(dirty.left, 0L, static_cast<LONG>(m_layerW));
    dirty.top = std::clamp(dirty.top, 0L, static_cast<LONG>(m_layerH));
    dirty.right = std::clamp(dirty.right, 0L, static_cast<LONG>(m_layerW));
    dirty.bottom = std::clamp(dirty.bottom, 0L, static_cast<LONG>(m_layerH));
    if (dirty.right <= dirty.left || dirty.bottom <= dirty.top) {
        StopAnimation();
        return;
    }

    // 只清零脏区
    if (m_canvasBits) {
        auto* base = static_cast<uint8_t*>(m_canvasBits);
        const size_t rowBytes = static_cast<size_t>(dirty.right - dirty.left) * 4;
        for (LONG y = dirty.top; y < dirty.bottom; ++y) {
            std::memset(base + (static_cast<size_t>(y) * static_cast<size_t>(m_layerW) + static_cast<size_t>(dirty.left)) * 4,
                        0, rowBytes);
        }
    }

    const float srcW = static_cast<float>(m_srcW);
    const float srcH = static_cast<float>(m_srcH);
    const float dstIconW = 26.0f;   // 收进图标时的最小宽度
    const float startCx = static_cast<float>(m_fromRect.left) + srcW * 0.5f;

    for (int i = 0; i < kBandCount; ++i) {
        const float t0 = static_cast<float>(i) / static_cast<float>(kBandCount);
        const float t1 = static_cast<float>(i + 1) / static_cast<float>(kBandCount);
        const int srcY = static_cast<int>(srcH * t0);
        const int srcBandH = std::max(1, static_cast<int>(srcH * (t1 - t0)));

        // 顶部先收缩、底部后收缩 → 颈部流动感（genie 曲线）
        const float local = std::clamp((e - t0 * 0.42f) / 0.58f, 0.0f, 1.0f);
        const float bandEase = EaseOut(local);

        // 宽度：从原始宽度缩到图标宽度；越靠顶收得越狠
        const float widthFactor = 1.0f - bandEase * (1.0f - dstIconW / srcW) * (1.25f - 0.5f * t0);
        const float dw = std::max(2.0f, srcW * std::clamp(widthFactor, 0.04f, 1.0f));

        // 位置：整体从原窗口滑向图标点，越靠顶越先到位
        const float cx = startCx + (static_cast<float>(m_toPoint.x) - startCx) * bandEase;
        const float srcBandY = static_cast<float>(m_fromRect.top) + srcH * t0;
        const float dy = srcBandY + (static_cast<float>(m_toPoint.y) - srcBandY) * bandEase;

        const int dstX = static_cast<int>(std::lround(cx - dw * 0.5f));
        const int dstY = static_cast<int>(std::lround(dy));
        const int dstW = static_cast<int>(std::lround(dw));
        const int dstH = std::max(1, static_cast<int>(std::lround(static_cast<float>(srcBandH) * (1.0f - 0.75f * bandEase))));

        if (dstY + dstH < 0 || dstY > m_layerH || dstX + dstW < 0 || dstX > m_layerW) {
            continue;
        }
        SetStretchBltMode(m_canvasDc, COLORONCOLOR);
        SetBrushOrgEx(m_canvasDc, 0, 0, nullptr);
        StretchBlt(m_canvasDc, dstX, dstY, dstW, dstH, m_srcDc, 0, srcY, m_srcW, srcBandH, SRCCOPY);
    }

    // 整体淡出（源图 alpha 已为不透明，StretchBlt 会原样保留 4 字节，无需逐像素后处理）
    const float fade = (p <= kFadeStart) ? 1.0f : std::max(0.0f, 1.0f - (p - kFadeStart) / (1.0f - kFadeStart));

    POINT dstPt{ 0, 0 };
    SIZE size{ m_layerW, m_layerH };
    POINT srcPt{ 0, 0 };
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = static_cast<BYTE>(std::clamp(fade * 255.0f, 0.0f, 255.0f));
    bf.AlphaFormat = AC_SRC_ALPHA;
    UPDATELAYEREDWINDOWINFO ulw{};
    ulw.cbSize = sizeof(ulw);
    ulw.hdcDst = nullptr;
    ulw.pptDst = &dstPt;
    ulw.psize = &size;
    ulw.hdcSrc = m_canvasDc;
    ulw.pptSrc = &srcPt;
    ulw.crKey = 0;
    ulw.pblend = &bf;
    ulw.dwFlags = ULW_ALPHA;
    ulw.prcDirty = &dirty;
    UpdateLayeredWindowIndirect(m_layeredHwnd, &ulw);

    // 推进时间
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const float dt = static_cast<float>(now.QuadPart - m_lastTick.QuadPart) / static_cast<float>(m_freq.QuadPart);
    m_lastTick = now;
    m_progress += dt / m_duration;
    if (m_progress >= 1.0f) {
        StopAnimation();
    }
}

} // namespace lg