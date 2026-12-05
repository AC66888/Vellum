#include "modules/island/IslandWindow.h"
#include "core/AppContext.h"
#include "core/GlassBackdrop.h"
#include "core/MediaService.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>

namespace lg {

namespace {
constexpr wchar_t kIslandOverlayClass[] = L"LiquidGlassIslandOverlay";
constexpr wchar_t kIslandBackdropClass[] = L"LiquidGlassIslandBackdrop";

enum WINDOWCOMPOSITIONATTRIB {
    WCA_ACCENT_POLICY = 19
};

enum ACCENT_STATE {
    ACCENT_ENABLE_ACRYLICBLURBEHIND = 4
};

struct ACCENT_POLICY {
    int AccentState;
    int AccentFlags;
    DWORD GradientColor;
    int AnimationId;
};

struct WINDOWCOMPOSITIONATTRIBDATA {
    WINDOWCOMPOSITIONATTRIB Attrib;
    PVOID pvData;
    SIZE_T cbData;
};

using SetWindowCompositionAttributeFn = BOOL(WINAPI*)(HWND, WINDOWCOMPOSITIONATTRIBDATA*);

bool PtInRectF(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

std::wstring FlattenSingleLine(const std::wstring& s) {
    std::wstring out;
    out.reserve(std::min<size_t>(s.size(), 96));
    for (wchar_t c : s) {
        if (c == L'\r' || c == L'\n' || c == L'\t') {
            if (!out.empty() && out.back() != L' ') {
                out.push_back(L' ');
            }
        } else {
            out.push_back(c);
        }
        if (out.size() >= 96) {
            break;
        }
    }
    return out;
}

// 智能提取邮件/剪贴板中的 4~8 位数字验证码（支持中英文常见关键词）
std::wstring ExtractVerificationCode(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    std::wstring lower = text;
    for (auto& c : lower) {
        if (c >= L'A' && c <= L'Z') {
            c = static_cast<wchar_t>(c - L'A' + L'a');
        }
    }
    const bool hasHint =
        lower.find(L"验证码") != std::wstring::npos ||
        lower.find(L"校验码") != std::wstring::npos ||
        lower.find(L"动态码") != std::wstring::npos ||
        lower.find(L"安全码") != std::wstring::npos ||
        lower.find(L"code") != std::wstring::npos ||
        lower.find(L"otp") != std::wstring::npos ||
        lower.find(L"verify") != std::wstring::npos ||
        lower.find(L"passcode") != std::wstring::npos;
    if (!hasHint) {
        return {};
    }
    for (size_t i = 0; i < text.size();) {
        if (text[i] >= L'0' && text[i] <= L'9') {
            size_t j = i;
            while (j < text.size() && text[j] >= L'0' && text[j] <= L'9') {
                ++j;
            }
            size_t len = j - i;
            if (len >= 4 && len <= 8) {
                return text.substr(i, len);
            }
            i = j;
        } else {
            ++i;
        }
    }
    return {};
}

bool CopyWideToSystemClipboard(HWND owner, const std::wstring& text) {
    if (text.empty() || !OpenClipboard(owner)) {
        return false;
    }
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hMem) {
        void* ptr = GlobalLock(hMem);
        if (ptr) {
            std::memcpy(ptr, text.c_str(), bytes);
            GlobalUnlock(hMem);
            SetClipboardData(CF_UNICODETEXT, hMem);
        } else {
            GlobalFree(hMem);
        }
    }
    CloseClipboard();
    return true;
}

} // namespace

IslandWindow::~IslandWindow() {
    Destroy();
}

bool IslandWindow::Create(AppContext& ctx) {
    m_ctx = &ctx;
    m_isLightTheme = ctx.IsLightTheme();
    m_pinned = ctx.ConfigMgr().Config().islandPinned;
    m_petEnabled = ctx.ConfigMgr().Config().islandPetEnabled;

    m_clipboard.Load();
    m_notes.Load();
    m_hydration.Load();
    UpdateHydrationTargets(true);
    RefreshPowerStatus();
    RefreshCompactClockText();

    HINSTANCE hInst = ctx.Instance();

    WNDCLASSEXW wcOverlay{};
    wcOverlay.cbSize = sizeof(wcOverlay);
    wcOverlay.lpfnWndProc = &IslandWindow::OverlayWndProc;
    wcOverlay.hInstance = hInst;
    wcOverlay.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wcOverlay.lpszClassName = kIslandOverlayClass;
    RegisterClassExW(&wcOverlay);

    WNDCLASSEXW wcBackdrop{};
    wcBackdrop.cbSize = sizeof(wcBackdrop);
    wcBackdrop.lpfnWndProc = &IslandWindow::BackdropWndProc;
    wcBackdrop.hInstance = hInst;
    wcBackdrop.lpszClassName = kIslandBackdropClass;
    RegisterClassExW(&wcBackdrop);

    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);
    m_workArea = mi.rcWork;

    // 纯单层 DirectComposition 苹果黑灵动岛（无需毛玻璃背板，绝无黑白块与闪烁，弹性变形丝滑 0 延迟）
    m_overlayHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kIslandOverlayClass,
        L"LiquidGlassIsland",
        WS_POPUP,
        0, 0, 420, 250,
        nullptr,
        nullptr,
        hInst,
        this);
    if (!m_overlayHwnd) {
        Destroy();
        return false;
    }

    m_dpiScale = static_cast<float>(GetDpiForWindow(m_overlayHwnd)) / 96.0f;
    m_overlayW = static_cast<int>(std::ceil(kMaxOverlayW * m_dpiScale));
    m_overlayH = static_cast<int>(std::ceil(kMaxOverlayH * m_dpiScale));
    int workW = m_workArea.right - m_workArea.left;
    m_overlayX = m_workArea.left + (workW - m_overlayW) / 2;
    m_overlayY = m_workArea.top + static_cast<int>(std::lround(kTopMarginDip * m_dpiScale));

    if (!CreateRenderResources() || !CreateTextFormats()) {
        Destroy();
        return false;
    }

    m_clipboard.AttachListener(m_overlayHwnd);

    // 复用全局 MediaService（零重复 SMTC 订阅与封面解码）
    ctx.Media().AddListener(this, [this]() {
        UpdateTargetSize();
        SyncLyricsAndPlaybackTimers();
        m_dirty = true;
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
    });

    ctx.Quota().AddListener(this, [this]() {
        if (m_expanded && m_activeTab == Tab::AiQuota && m_ctx) {
            m_dirty = true;
            m_ctx->RequestFrame();
        }
    });

    ctx.Mail().AddListener(this, [this](const MailHeaderItem* newMail) {
        if (newMail && !m_fullscreenHidden && !m_expanded && m_overlayHwnd) {
            // 新邮件到达：收起态灵动岛丝滑横展 4.5 秒弹出通知胶囊
            m_mailAlertActive = true;
            m_mailAlertItem = *newMail;
            UpdateTargetSize();
            m_dirty = true;
            SetTimer(m_overlayHwnd, kTimerMailAlert, 4500, nullptr);
            if (m_ctx) {
                m_ctx->RequestFrame();
            }
        } else if (m_expanded && m_activeTab == Tab::Mail && m_ctx) {
            m_dirty = true;
            m_ctx->RequestFrame();
        }
    });

    UpdateTargetSize();
    m_width.Snap(m_width.target);
    m_height.Snap(m_height.target);
    m_radius.Snap(m_radius.target);
    m_topOffsetY.Snap(m_topOffsetY.target);
    m_collapsedContentAlpha.Snap(m_collapsedContentAlpha.target);
    m_expandAlpha.Snap(m_expanded ? 1.0f : 0.0f);

    SyncWindowBounds();

    if (!ctx.IsFullscreen()) {
        ShowWindow(m_overlayHwnd, SW_SHOWNOACTIVATE);
        ScheduleMinuteClockTimer();
        if (m_petEnabled) {
            RegisterMouseRawInput(true);
            ScheduleNextPetBlink();
        }
        SyncLyricsAndPlaybackTimers();
        ctx.RequestFrame();
    } else {
        m_fullscreenHidden = true;
    }

    return true;
}

void IslandWindow::Destroy() {
    if (m_ctx) {
        m_ctx->Media().RemoveListener(this);
        m_ctx->Quota().RemoveListener(this);
        m_ctx->Mail().RemoveListener(this);
    }
    if (m_overlayHwnd) {
        RegisterMouseRawInput(false);
        KillTimer(m_overlayHwnd, kTimerAutoCollapse);
        KillTimer(m_overlayHwnd, kTimerMinuteClock);
        KillTimer(m_overlayHwnd, kTimerToastClear);
        KillTimer(m_overlayHwnd, kTimerHoverExpand);
        KillTimer(m_overlayHwnd, kTimerPetBlink);
        KillTimer(m_overlayHwnd, kTimerNextLyric);
        KillTimer(m_overlayHwnd, kTimerPlaybackTick);
        KillTimer(m_overlayHwnd, kTimerMailAlert);
        KillTimer(m_overlayHwnd, kTimerTabDwell);
        KillTimer(m_overlayHwnd, kTimerSysPerf);
        KillTimer(m_overlayHwnd, kTimerFocusTick);
        m_clipboard.DetachListener(m_overlayHwnd);
    }

    m_centerSmallFormat.Reset();
    m_titleFormat.Reset();
    m_smallBoldFormat.Reset();
    m_smallFormat.Reset();
    ReleaseRenderResources();

    if (m_overlayHwnd) {
        DestroyWindow(m_overlayHwnd);
        m_overlayHwnd = nullptr;
    }
    if (m_backdropHwnd) {
        DestroyWindow(m_backdropHwnd);
        m_backdropHwnd = nullptr;
    }
    m_lastBackdropW = 0;
    m_lastBackdropH = 0;
    m_lastBackdropR = 0;
    m_ctx = nullptr;
}

bool IslandWindow::CreateRenderResources() {
    ReleaseRenderResources();
    if (!m_ctx || !m_overlayHwnd) {
        return false;
    }
    auto& graphics = m_ctx->Graphics();
    if (!graphics.CreateD2DDeviceContext(m_d2dContext)) {
        return false;
    }
    if (!graphics.CreateSwapChainForComposition(
            static_cast<UINT>(std::max(m_overlayW, 1)),
            static_cast<UINT>(std::max(m_overlayH, 1)),
            m_swapChain)) {
        return false;
    }
    if (!BindBackBuffer()) {
        return false;
    }

    IDCompositionDesktopDevice* dcomp = graphics.DCompDevice();
    if (!dcomp) {
        return false;
    }
    if (FAILED(dcomp->CreateTargetForHwnd(m_overlayHwnd, TRUE, &m_dcompTarget))) {
        return false;
    }
    if (FAILED(dcomp->CreateVisual(&m_dcompVisual))) {
        return false;
    }
    if (FAILED(m_dcompVisual->SetContent(m_swapChain.Get()))) {
        return false;
    }
    if (FAILED(m_dcompTarget->SetRoot(m_dcompVisual.Get()))) {
        return false;
    }
    if (FAILED(dcomp->Commit())) {
        return false;
    }
    return true;
}

void IslandWindow::ReleaseRenderResources() {
    if (m_d2dContext) {
        m_d2dContext->SetTarget(nullptr);
    }
    m_targetBitmap.Reset();
    m_dcompVisual.Reset();
    m_dcompTarget.Reset();
    m_swapChain.Reset();
    m_d2dContext.Reset();
}

bool IslandWindow::BindBackBuffer() {
    if (!m_swapChain || !m_d2dContext) {
        return false;
    }
    m_d2dContext->SetTarget(nullptr);
    m_targetBitmap.Reset();

    Microsoft::WRL::ComPtr<IDXGISurface> surface;
    if (FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&surface)))) {
        return false;
    }
    float dpi = 96.0f * m_dpiScale;
    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi,
        dpi);
    if (FAILED(m_d2dContext->CreateBitmapFromDxgiSurface(surface.Get(), &props, &m_targetBitmap))) {
        return false;
    }
    m_d2dContext->SetDpi(dpi, dpi);
    m_d2dContext->SetTarget(m_targetBitmap.Get());
    return true;
}

bool IslandWindow::CreateTextFormats() {
    if (!m_ctx) {
        return false;
    }
    IDWriteFactory* dw = m_ctx->Graphics().DWriteFactory();
    if (!dw) {
        return false;
    }

    auto makeFmt = [&](float size, DWRITE_FONT_WEIGHT weight, DWRITE_TEXT_ALIGNMENT align,
                       Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) -> bool {
        if (FAILED(dw->CreateTextFormat(L"Segoe UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                        DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &out))) {
            return false;
        }
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        out->SetTextAlignment(align);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
        if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(out.Get(), &ellipsis))) {
            out->SetTrimming(&trim, ellipsis.Get());
        }
        return true;
    };

    return makeFmt(12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, m_smallFormat) &&
           makeFmt(12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, m_smallBoldFormat) &&
           makeFmt(15.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, m_titleFormat) &&
           makeFmt(12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, m_centerSmallFormat);
}

void IslandWindow::ApplyBackdropAcrylic(bool /*isLightTheme*/) {
    GlassBackdrop::ApplyAcrylic(m_backdropHwnd, 0x06000000u);
}

void IslandWindow::UpdateBackdropRoundRegion(int widthPx, int heightPx, int radiusPx) {
    if (!m_backdropHwnd || widthPx <= 0 || heightPx <= 0) {
        return;
    }
    if (widthPx == m_lastBackdropW && heightPx == m_lastBackdropH && radiusPx == m_lastBackdropR) {
        return;
    }
    m_lastBackdropW = widthPx;
    m_lastBackdropH = heightPx;
    m_lastBackdropR = radiusPx;

    // 每一变形帧均按当前实时物理像素半径向内微缩 1px 裁剪，确保动画全过程零四角溢出
    GlassBackdrop::ApplyRoundedClip(m_backdropHwnd, widthPx, heightPx, m_radius.value, m_dpiScale);
}

void IslandWindow::SyncWindowBounds() {
    if (!m_overlayHwnd) {
        return;
    }
    m_allowElevate = true;
    SetWindowPos(
        m_overlayHwnd,
        HWND_BOTTOM,
        m_overlayX,
        m_overlayY,
        m_overlayW,
        m_overlayH,
        SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    m_allowElevate = false;
}

void IslandWindow::UpdateTargetSize() {
    if (m_expanded) {
        m_width.target = kExpandedW;
        m_height.target = kExpandedH;
        m_radius.target = 24.0f;
        m_topOffsetY.target = 6.0f;
        m_collapsedContentAlpha.target = 0.0f;
        m_expandAlpha.target = 1.0f;
        return;
    }

    if (m_mailAlertActive) {
        m_width.target = 368.0f;
        m_height.target = 40.0f;
        m_radius.target = 20.0f;
        m_topOffsetY.target = 6.0f;
        m_collapsedContentAlpha.target = 1.0f;
        m_expandAlpha.target = 0.0f;
        return;
    }

    const bool isPlaying = m_ctx && m_ctx->Media().State().hasSession && m_ctx->Media().State().isPlaying;
    if (isPlaying || m_focusRunning) {
        m_width.target = m_hasBattery ? 288.0f : 234.0f;
        m_height.target = 36.0f;
        m_radius.target = 18.0f;
        m_topOffsetY.target = 6.0f;
        m_collapsedContentAlpha.target = 1.0f;
        m_expandAlpha.target = 0.0f;
        return;
    }

    if (m_trackingMouse) {
        m_width.target = m_hasBattery ? 168.0f : 118.0f;
        m_height.target = 34.0f;
        m_radius.target = 17.0f;
        m_topOffsetY.target = 6.0f;
        m_collapsedContentAlpha.target = 1.0f;
        m_expandAlpha.target = 0.0f;
        return;
    }

    // 无操作静默态：自动贴合屏幕顶部收起为极简苹果灵动条，不遮挡视野，鼠标靠近立即弹性滑出
    m_width.target = 98.0f;
    m_height.target = 13.0f;
    m_radius.target = 6.5f;
    m_topOffsetY.target = -3.0f;
    m_collapsedContentAlpha.target = 0.0f;
    m_expandAlpha.target = 0.0f;
}

void IslandWindow::SetExpanded(bool expanded) {
    if (m_expanded == expanded) {
        return;
    }
    m_expanded = expanded;
    if (!m_expanded) {
        m_inputFocused = false;
    }
    m_dirty = true;
    UpdateTargetSize();
    SyncSysPerfTimer();
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

void IslandWindow::SyncSysPerfTimer() {
    if (!m_overlayHwnd) {
        return;
    }
    if (m_expanded && m_activeTab == Tab::Overview && !m_fullscreenHidden) {
        SampleSystemPerformance();
        SetTimer(m_overlayHwnd, kTimerSysPerf, 1000, nullptr);
    } else {
        KillTimer(m_overlayHwnd, kTimerSysPerf);
    }
}

void IslandWindow::SampleSystemPerformance() {
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys > 0) {
        m_ramPercent = static_cast<float>(ms.dwMemoryLoad);
        m_ramTotalGb = static_cast<float>(static_cast<double>(ms.ullTotalPhys) / (1024.0 * 1024.0 * 1024.0));
        m_ramUsedGb = static_cast<float>(static_cast<double>(ms.ullTotalPhys - ms.ullAvailPhys) / (1024.0 * 1024.0 * 1024.0));
    }

    FILETIME ftIdle{}, ftKernel{}, ftUser{};
    if (GetSystemTimes(&ftIdle, &ftKernel, &ftUser)) {
        auto toU64 = [](const FILETIME& ft) -> ULONGLONG {
            return (static_cast<ULONGLONG>(ft.dwHighDateTime) << 32) | static_cast<ULONGLONG>(ft.dwLowDateTime);
        };
        ULONGLONG idle = toU64(ftIdle);
        ULONGLONG kernel = toU64(ftKernel);
        ULONGLONG user = toU64(ftUser);
        if (m_prevCpuKernel != 0 || m_prevCpuUser != 0) {
            ULONGLONG dIdle = idle - m_prevCpuIdle;
            ULONGLONG dTotal = (kernel - m_prevCpuKernel) + (user - m_prevCpuUser);
            if (dTotal > 0) {
                double busy = static_cast<double>(dTotal > dIdle ? (dTotal - dIdle) : 0) * 100.0 / static_cast<double>(dTotal);
                m_cpuPercent = static_cast<float>(std::clamp(busy, 0.0, 100.0));
            }
        }
        m_prevCpuIdle = idle;
        m_prevCpuKernel = kernel;
        m_prevCpuUser = user;
    }
}

void IslandWindow::RefreshPowerStatus() {
    SYSTEM_POWER_STATUS sps{};
    if (GetSystemPowerStatus(&sps) &&
        sps.BatteryFlag != 255 &&
        (sps.BatteryFlag & 128) == 0 &&
        sps.BatteryLifePercent <= 100) {
        m_hasBattery = true;
        m_batteryPercent = static_cast<int>(sps.BatteryLifePercent);
        m_isCharging = (sps.ACLineStatus == 1);
    } else {
        m_hasBattery = false;
        m_isCharging = false;
        m_batteryPercent = 100;
    }
}

void IslandWindow::RefreshCompactClockText() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[16]{};
    swprintf_s(buf, L"%02u:%02u", st.wHour, st.wMinute);
    m_compactTimeText = buf;

    static constexpr const wchar_t* kWeekdays[7] = { L"周日", L"周一", L"周二", L"周三", L"周四", L"周五", L"周六" };
    wchar_t dbuf[32]{};
    swprintf_s(dbuf, L"%u月%02u日 %s", st.wMonth, st.wDay, kWeekdays[st.wDayOfWeek % 7]);
    m_compactDateText = dbuf;
}

void IslandWindow::ScheduleMinuteClockTimer() {
    if (!m_overlayHwnd) {
        return;
    }
    SYSTEMTIME st{};
    GetLocalTime(&st);
    // 对齐到下一个整分触发，无空转
    UINT remainMs = static_cast<UINT>((60 - st.wSecond) * 1000 - st.wMilliseconds + 20);
    remainMs = std::clamp(remainMs, 200u, 61000u);
    SetTimer(m_overlayHwnd, kTimerMinuteClock, remainMs, nullptr);
}

void IslandWindow::ShowToast(const std::wstring& msg) {
    m_toastText = msg;
    m_dirty = true;
    if (m_overlayHwnd) {
        SetTimer(m_overlayHwnd, kTimerToastClear, 1500, nullptr);
    }
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

void IslandWindow::UpdateHydrationTargets(bool snap) {
    m_hydration.EnsureToday();
    int ml = m_hydration.CurrentMl();
    float b1 = std::clamp(static_cast<float>(ml) / static_cast<float>(HydrationStore::kBucketMl), 0.0f, 1.0f);
    float b2 = std::clamp(static_cast<float>(ml - HydrationStore::kBucketMl) / static_cast<float>(HydrationStore::kBucketMl), 0.0f, 1.0f);
    if (snap) {
        m_bucket1Fill.Snap(b1);
        m_bucket2Fill.Snap(b2);
    } else {
        m_bucket1Fill.target = b1;
        m_bucket2Fill.target = b2;
    }
}

void IslandWindow::SyncLyricsAndPlaybackTimers() {
    if (!m_overlayHwnd || !m_ctx) {
        return;
    }
    KillTimer(m_overlayHwnd, kTimerNextLyric);
    KillTimer(m_overlayHwnd, kTimerPlaybackTick);

    const MediaState& media = m_ctx->Media().State();
    if (m_fullscreenHidden || !media.hasSession) {
        m_currentLyric.clear();
        return;
    }

    double pos = m_ctx->Media().CurrentPositionSec();
    std::wstring lyric;
    double secToNext = -1.0;
    m_ctx->Media().GetCurrentLyric(pos, lyric, secToNext);
    if (lyric != m_currentLyric) {
        m_currentLyric = std::move(lyric);
        m_lyricFade.Snap(0.15f);
        m_lyricFade.target = 1.0f;
    }

    if (media.isPlaying) {
        if (secToNext > 0.0) {
            UINT ms = static_cast<UINT>(std::clamp(secToNext * 1000.0 + 25.0, 60.0, 60000.0));
            SetTimer(m_overlayHwnd, kTimerNextLyric, ms, nullptr);
        }
        if (media.hasTimeline && media.durationSec > 0.0) {
            // 仅播放且具备时间线时每秒轻刷进度条，暂停/全屏立即 KillTimer 归零
            SetTimer(m_overlayHwnd, kTimerPlaybackTick, 1000, nullptr);
        }
    }
}

D2D1_RECT_F IslandWindow::MusicSeekBarRect() const {
D2D1_RECT_F cap = CurrentCapsuleRectDip();
    D2D1_RECT_F contentRect = D2D1::RectF(cap.left + 16.0f, cap.top + 52.0f, cap.right - 16.0f, cap.bottom - 14.0f);
    return D2D1::RectF(contentRect.left + 4.0f, contentRect.bottom - 34.0f, contentRect.right - 4.0f, contentRect.bottom - 14.0f);
}

void IslandWindow::HandleMusicSeekDrag(float dipX) {
    if (!m_ctx) {
        return;
    }
    const MediaState& media = m_ctx->Media().State();
    if (!media.hasTimeline || media.durationSec <= 0.0) {
        return;
    }
    D2D1_RECT_F bar = MusicSeekBarRect();
    float trackL = bar.left + 38.0f;
    float trackR = bar.right - 38.0f;
    if (trackR <= trackL) {
        return;
    }
    float ratio = std::clamp((dipX - trackL) / (trackR - trackL), 0.0f, 1.0f);
    m_ctx->Media().SeekToSeconds(ratio * media.durationSec);
    SyncLyricsAndPlaybackTimers();
    m_ctx->RequestFrame();
}

void IslandWindow::SetPetEnabled(bool enabled) {
    m_petEnabled = enabled;
    if (!m_overlayHwnd) {
        return;
    }
    if (m_petEnabled && !m_fullscreenHidden) {
        RegisterMouseRawInput(true);
        ScheduleNextPetBlink();
    } else {
        RegisterMouseRawInput(false);
        KillTimer(m_overlayHwnd, kTimerPetBlink);
        m_petBlinking = false;
        m_petHovered = false;
    }
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

void IslandWindow::RegisterMouseRawInput(bool enable) {
    if (!m_overlayHwnd) {
        return;
    }
    if (enable == m_rawInputRegistered) {
        return;
    }
    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01; // HID_USAGE_PAGE_GENERIC
    rid.usUsage = 0x02;     // HID_USAGE_GENERIC_MOUSE
    rid.dwFlags = enable ? RIDEV_INPUTSINK : RIDEV_REMOVE;
    rid.hwndTarget = enable ? m_overlayHwnd : nullptr;
    if (RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
        m_rawInputRegistered = enable;
    }
}

void IslandWindow::ScheduleNextPetBlink() {
    if (!m_overlayHwnd || !m_petEnabled || m_fullscreenHidden) {
        return;
    }
    static std::mt19937 rng{ std::random_device{}() };
    std::uniform_int_distribution<UINT> dist(3200, 6200);
    SetTimer(m_overlayHwnd, kTimerPetBlink, dist(rng), nullptr);
}

void IslandWindow::UpdatePetGazeFromGlobalCursor() {
    if (!m_petEnabled || m_fullscreenHidden || !m_overlayHwnd) {
        return;
    }
    POINT pt{};
    if (!GetCursorPos(&pt)) {
        return;
    }
    float petScreenX = static_cast<float>(m_overlayX) + m_petCenterDipX * m_dpiScale;
    float petScreenY = static_cast<float>(m_overlayY) + m_petCenterDipY * m_dpiScale;

    float dx = static_cast<float>(pt.x) - petScreenX;
    float dy = static_cast<float>(pt.y) - petScreenY;
    float dist = std::sqrt(dx * dx + dy * dy);

    // 距离越近视角越柔和，平滑归一化到 [-1, 1]
    float normScale = std::min(dist / (220.0f * m_dpiScale), 1.0f);
    float tx = (dist > 1.0f) ? (dx / dist) * normScale : 0.0f;
    float ty = (dist > 1.0f) ? (dy / dist) * normScale : 0.0f;

    bool nowHovered = dist <= (m_petRadiusDip * 1.45f * m_dpiScale);
    bool changed = (nowHovered != m_petHovered) ||
                   (std::fabs(tx - m_petLookX.target) > 0.015f) ||
                   (std::fabs(ty - m_petLookY.target) > 0.015f);

    m_petHovered = nowHovered;
    m_petLookX.target = tx;
    m_petLookY.target = ty;

    if (changed && m_ctx) {
        m_ctx->RequestFrame();
    }
}

void IslandWindow::DrawCompanionPet(ID2D1DeviceContext* dc, float cx, float cy, float r, float alpha) {
    using Microsoft::WRL::ComPtr;
    m_petCenterDipX = cx;
    m_petCenterDipY = cy;
    m_petRadiusDip = r;

    // 1. 柔和液态微光光晕
    D2D1_GRADIENT_STOP auraStops[2]{
        { 0.0f, m_petHovered ? D2D1::ColorF(1.0f, 0.68f, 0.85f, 0.50f * alpha)
                             : D2D1::ColorF(0.45f, 0.85f, 1.0f, 0.45f * alpha) },
        { 1.0f, D2D1::ColorF(0.45f, 0.85f, 1.0f, 0.0f) }
    };
    ComPtr<ID2D1GradientStopCollection> auraCol;
    if (SUCCEEDED(dc->CreateGradientStopCollection(auraStops, 2, &auraCol))) {
        ComPtr<ID2D1RadialGradientBrush> auraBrush;
        if (SUCCEEDED(dc->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(D2D1::Point2F(cx, cy), D2D1::Point2F(0.0f, 0.0f), r * 1.55f, r * 1.55f),
                auraCol.Get(),
                &auraBrush))) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r * 1.55f, r * 1.55f), auraBrush.Get());
        }
    }

    // 2. 液态玻璃精灵球体（带左上径向高光）
    D2D1_GRADIENT_STOP bodyStops[2]{
        { 0.0f, D2D1::ColorF(0.75f, 0.94f, 1.0f, 0.95f * alpha) },
        { 1.0f, m_petHovered ? D2D1::ColorF(0.58f, 0.66f, 1.0f, 0.92f * alpha)
                             : D2D1::ColorF(0.24f, 0.56f, 0.96f, 0.92f * alpha) }
    };
    ComPtr<ID2D1GradientStopCollection> bodyCol;
    if (SUCCEEDED(dc->CreateGradientStopCollection(bodyStops, 2, &bodyCol))) {
        ComPtr<ID2D1RadialGradientBrush> bodyBrush;
        if (SUCCEEDED(dc->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(D2D1::Point2F(cx - r * 0.3f, cy - r * 0.35f), D2D1::Point2F(0.0f, 0.0f), r * 1.25f, r * 1.25f),
                bodyCol.Get(),
                &bodyBrush))) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), bodyBrush.Get());
        }
    }

    // 3. 灵动双眼（瞳孔与轻微脸部偏移平滑跟随全屏鼠标指针）
    float faceX = cx + m_petLookX.value * (r * 0.24f);
    float faceY = cy + m_petLookY.value * (r * 0.20f);
    float eyeSep = r * 0.34f;

    ComPtr<ID2D1SolidColorBrush> eyeBrush;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.06f, 0.09f, 0.16f, 0.96f * alpha), &eyeBrush);
    ComPtr<ID2D1SolidColorBrush> glintBrush;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f * alpha), &glintBrush);

    if (eyeBrush) {
        if (m_petHovered) {
            // 鼠标悬停到精灵上时呈现开心眯眼 ^ ^
            for (int side : { -1, 1 }) {
                float ex = faceX + side * eyeSep;
                dc->DrawLine(D2D1::Point2F(ex - r * 0.16f, faceY + r * 0.06f),
                             D2D1::Point2F(ex, faceY - r * 0.10f), eyeBrush.Get(), 1.35f);
                dc->DrawLine(D2D1::Point2F(ex, faceY - r * 0.10f),
                             D2D1::Point2F(ex + r * 0.16f, faceY + r * 0.06f), eyeBrush.Get(), 1.35f);
            }
        } else {
            // 自然眨眼压扁系数（1.0=睁眼，0.12=闭眼）
            float openFactor = 1.0f;
            if (m_petBlinking) {
                openFactor = std::max(0.12f, 1.0f - std::sin(m_petBlinkPhase * 3.1415926f));
            }
            float eyeRx = r * 0.14f;
            float eyeRy = r * 0.20f * openFactor;
            for (int side : { -1, 1 }) {
                float ex = faceX + side * eyeSep;
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ex, faceY), eyeRx, eyeRy), eyeBrush.Get());
                if (openFactor > 0.55f && glintBrush) {
                    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ex - eyeRx * 0.35f, faceY - eyeRy * 0.35f),
                                                  eyeRx * 0.35f, eyeRx * 0.35f),
                                    glintBrush.Get());
                }
            }
        }
    }

    // 4. 球体边缘高光描边
    ComPtr<ID2D1SolidColorBrush> rimBrush;
    if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.55f * alpha), &rimBrush))) {
        dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r - 0.4f, r - 0.4f), rimBrush.Get(), 0.8f);
    }
}

D2D1_RECT_F IslandWindow::CurrentCapsuleRectDip() const {
    float overlayDipW = static_cast<float>(m_overlayW) / m_dpiScale;
    float left = (overlayDipW - m_width.value) * 0.5f;
    float top = m_topOffsetY.value;
    return D2D1::RectF(left, top, left + m_width.value, top + m_height.value);
}

bool IslandWindow::IsPointInCurrentCapsule(float dipX, float dipY) const {
    D2D1_RECT_F cap = CurrentCapsuleRectDip();
    if (!m_expanded && m_height.value < 22.0f) {
        // 收顶静默态扩大顶部感应区，鼠标轻触屏幕顶部居中即刻唤出
        cap.left -= 14.0f;
        cap.right += 14.0f;
        cap.top = 0.0f;
        cap.bottom = std::max(cap.bottom + 8.0f, 20.0f);
    }
    return PtInRectF(cap, dipX, dipY);
}

bool IslandWindow::IsPointInNotesInput(float dipX, float dipY) const {
    if (!m_expanded || m_activeTab != Tab::Notes) {
        return false;
    }
D2D1_RECT_F cap = CurrentCapsuleRectDip();
    D2D1_RECT_F inputRect = D2D1::RectF(cap.left + 16.0f, cap.top + 52.0f, cap.right - 56.0f, cap.top + 82.0f);
    return PtInRectF(inputRect, dipX, dipY);
}

bool IslandWindow::StepAndRender(float dt) {
    if (!m_d2dContext || !m_swapChain || !m_ctx || m_fullscreenHidden) {
        return false;
    }

    bool animating = false;
    // 苹果灵动岛果冻弹性阻尼弹簧（欠阻尼轻度过冲回弹，灵动自然）
    if (m_width.Step(dt, 340.0f, 21.5f)) {
        animating = true;
    }
    if (m_height.Step(dt, 340.0f, 21.5f)) {
        animating = true;
    }
    if (m_radius.Step(dt, 360.0f, 24.0f)) {
        animating = true;
    }
    if (m_topOffsetY.Step(dt, 360.0f, 24.0f)) {
        animating = true;
    }
    if (m_collapsedContentAlpha.Step(dt, 380.0f, 32.0f)) {
        animating = true;
    }
    if (m_expandAlpha.Step(dt, 380.0f, 30.0f)) {
        animating = true;
    }
    if (m_tabPillX.Step(dt, 420.0f, 25.0f)) {
        animating = true;
    }
    if (m_tabContentAlpha.Step(dt, 380.0f, 34.0f)) {
        animating = true;
    }
    if (m_lyricFade.Step(dt, 260.0f, 28.0f)) {
        animating = true;
    }
    if (m_bucket1Fill.Step(dt, 240.0f, 24.0f)) {
        animating = true;
    }
    if (m_bucket2Fill.Step(dt, 240.0f, 24.0f)) {
        animating = true;
    }
    if (m_petEnabled) {
        if (m_petLookX.Step(dt, 280.0f, 26.0f)) {
            animating = true;
        }
        if (m_petLookY.Step(dt, 280.0f, 26.0f)) {
            animating = true;
        }
        if (m_petBlinking) {
            m_petBlinkPhase += dt / 0.16f;
            if (m_petBlinkPhase >= 1.0f) {
                m_petBlinking = false;
                m_petBlinkPhase = 0.0f;
            } else {
                animating = true;
            }
        }
    }

    if (!animating && !m_dirty) {
        return false;
    }
    m_dirty = false;

D2D1_RECT_F cap = CurrentCapsuleRectDip();

    m_d2dContext->BeginDraw();
    m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
    m_d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    DrawGlassCapsule(m_d2dContext.Get(), cap, m_radius.value);

    // 裁剪内容到当前胶囊边界，防止形态过渡期间内容溢出
    Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> clipGeom;
    D2D1_ROUNDED_RECT clipRR = D2D1::RoundedRect(cap, m_radius.value, m_radius.value);
    if (SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreateRoundedRectangleGeometry(clipRR, &clipGeom))) {
        Microsoft::WRL::ComPtr<ID2D1Layer> layer;
        if (SUCCEEDED(m_d2dContext->CreateLayer(&layer))) {
            m_d2dContext->PushLayer(D2D1::LayerParameters(cap, clipGeom.Get()), layer.Get());

            float collapsedAlpha = std::clamp(1.0f - m_expandAlpha.value * 1.8f, 0.0f, 1.0f) *
                                   std::clamp(m_collapsedContentAlpha.value, 0.0f, 1.0f);
            float expandedAlpha = std::clamp((m_expandAlpha.value - 0.25f) * 1.35f, 0.0f, 1.0f);

            if (collapsedAlpha > 0.01f) {
                DrawCollapsedContent(m_d2dContext.Get(), cap, collapsedAlpha);
            }
            if (expandedAlpha > 0.01f) {
                DrawExpandedContent(m_d2dContext.Get(), cap, expandedAlpha);
            }

            m_d2dContext->PopLayer();
        }
    }

    HRESULT hr = m_d2dContext->EndDraw();
    if (SUCCEEDED(hr)) {
        hr = m_swapChain->Present(0, 0);
        if (SUCCEEDED(hr)) {
            if (IDCompositionDesktopDevice* dcomp = m_ctx->Graphics().DCompDevice()) {
                dcomp->Commit();
            }
            return animating;
        }
    }

    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == D2DERR_RECREATE_TARGET) {
        m_ctx->HandleDeviceLost();
    }
    return false;
}

void IslandWindow::DrawGlassCapsule(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float radius) {
    using Microsoft::WRL::ComPtr;
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rect, radius, radius);

    // 1. 柔和外圈深色悬浮投影（让苹果黑灵动岛呈现真实立体悬浮感）
    struct ShadowPass {
        float spread;
        float offsetY;
        float opacity;
    };
    static constexpr ShadowPass kShadowPasses[] = {
        { 12.0f, 8.0f, 0.035f },
        {  8.0f, 5.5f, 0.060f },
        {  4.5f, 3.2f, 0.095f },
        {  2.0f, 1.5f, 0.130f }
    };
    for (const auto& sp : kShadowPasses) {
        ComPtr<ID2D1SolidColorBrush> sb;
        if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, sp.opacity), &sb))) {
            D2D1_RECT_F sr = D2D1::RectF(
                rect.left - sp.spread,
                rect.top - sp.spread * 0.35f + sp.offsetY,
                rect.right + sp.spread,
                rect.bottom + sp.spread * 0.65f + sp.offsetY);
            float srad = radius + sp.spread * 0.55f;
            dc->FillRoundedRectangle(D2D1::RoundedRect(sr, srad, srad), sb.Get());
        }
    }

    // 2. 收起态与展开态统一纯正 Apple 曜石黑（#050608 -> #0C0D12）+ 光标跟随克制氛围微光晕
    D2D1_GRADIENT_STOP blackStops[2]{
        { 0.0f, D2D1::ColorF(0.035f, 0.038f, 0.048f, 0.985f) },
        { 1.0f, D2D1::ColorF(0.015f, 0.018f, 0.024f, 0.992f) }
    };
    ComPtr<ID2D1GradientStopCollection> blackCol;
    if (SUCCEEDED(dc->CreateGradientStopCollection(blackStops, 2, &blackCol))) {
        ComPtr<ID2D1LinearGradientBrush> blackBrush;
        if (SUCCEEDED(dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(rect.left, rect.top), D2D1::Point2F(rect.left, rect.bottom)),
                blackCol.Get(),
                &blackBrush))) {
            dc->FillRoundedRectangle(rr, blackBrush.Get());
        }
    }

    if (m_trackingMouse && m_mouseDipX >= 0.0f && m_expanded) {
        ComPtr<ID2D1RoundedRectangleGeometry> glowClip;
        ComPtr<ID2D1Layer> glowLayer;
        if (m_ctx && SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreateRoundedRectangleGeometry(rr, &glowClip)) &&
            SUCCEEDED(dc->CreateLayer(&glowLayer))) {
            dc->PushLayer(D2D1::LayerParameters(rect, glowClip.Get()), glowLayer.Get());
            const bool playing = m_ctx->Media().State().isPlaying;
            D2D1_GRADIENT_STOP gStops[2]{
                { 0.0f, playing ? D2D1::ColorF(0.45f, 0.52f, 1.0f, 0.16f) : D2D1::ColorF(0.42f, 0.78f, 1.0f, 0.13f) },
                { 1.0f, D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f) }
            };
            ComPtr<ID2D1GradientStopCollection> gCol;
            if (SUCCEEDED(dc->CreateGradientStopCollection(gStops, 2, &gCol))) {
                ComPtr<ID2D1RadialGradientBrush> gBr;
                if (SUCCEEDED(dc->CreateRadialGradientBrush(
                        D2D1::RadialGradientBrushProperties(D2D1::Point2F(m_mouseDipX, m_mouseDipY), D2D1::Point2F(0.0f, 0.0f), 130.0f, 130.0f),
                        gCol.Get(), &gBr))) {
                    dc->FillRectangle(rect, gBr.Get());
                }
            }
            dc->PopLayer();
        }
    }

    // 3. 极细钛金暗边高光（模拟 iPhone 灵动岛微弱边缘光泽）
    D2D1_GRADIENT_STOP borderStops[3]{
        { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.20f) },
        { 0.5f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.07f) },
        { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f) }
    };
    ComPtr<ID2D1GradientStopCollection> borderCol;
    if (SUCCEEDED(dc->CreateGradientStopCollection(borderStops, 3, &borderCol))) {
        ComPtr<ID2D1LinearGradientBrush> borderBrush;
        if (SUCCEEDED(dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(rect.left, rect.top), D2D1::Point2F(rect.left, rect.bottom)),
                borderCol.Get(),
                &borderBrush))) {
            D2D1_ROUNDED_RECT strokeRR = D2D1::RoundedRect(
                D2D1::RectF(rect.left + 0.6f, rect.top + 0.6f, rect.right - 0.6f, rect.bottom - 0.6f),
                std::max(radius - 0.6f, 1.0f),
                std::max(radius - 0.6f, 1.0f));
            dc->DrawRoundedRectangle(strokeRR, borderBrush.Get(), 1.0f);
        }
    }
}

void IslandWindow::DrawBatteryBadge(ID2D1DeviceContext* dc, float rightX, float centerY, float alpha) {
    if (!m_hasBattery) {
        return;
    }
    using Microsoft::WRL::ComPtr;

    D2D1_COLOR_F fg = D2D1::ColorF(0.95f, 0.97f, 1.0f, 0.92f * alpha);

    ComPtr<ID2D1SolidColorBrush> textBrush;
    dc->CreateSolidColorBrush(fg, &textBrush);

    wchar_t pctBuf[16]{};
    swprintf_s(pctBuf, L"%d%%", m_batteryPercent);
    if (m_smallFormat && textBrush) {
        D2D1_RECT_F txtRect = D2D1::RectF(rightX - 34.0f, centerY - 10.0f, rightX, centerY + 10.0f);
        dc->DrawTextW(pctBuf, static_cast<UINT32>(wcslen(pctBuf)), m_smallFormat.Get(), txtRect, textBrush.Get());
    }

    // 迷你矢量电池图标
    float bx = rightX - 54.0f;
    float by = centerY - 5.0f;
    D2D1_ROUNDED_RECT body = D2D1::RoundedRect(D2D1::RectF(bx, by, bx + 16.0f, by + 10.0f), 2.5f, 2.5f);
    if (textBrush) {
        dc->DrawRoundedRectangle(body, textBrush.Get(), 1.1f);
        dc->FillRectangle(D2D1::RectF(bx + 16.2f, centerY - 2.2f, bx + 17.8f, centerY + 2.2f), textBrush.Get());
    }

    D2D1_COLOR_F fillColor = m_isCharging
        ? D2D1::ColorF(0.28f, 0.88f, 0.48f, 0.95f * alpha)
        : (m_batteryPercent <= 20 ? D2D1::ColorF(0.96f, 0.35f, 0.32f, 0.95f * alpha) : fg);
    ComPtr<ID2D1SolidColorBrush> fillBrush;
    dc->CreateSolidColorBrush(fillColor, &fillBrush);
    if (fillBrush) {
        float fillW = std::clamp(static_cast<float>(m_batteryPercent) / 100.0f, 0.05f, 1.0f) * 12.4f;
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(bx + 1.8f, by + 1.8f, bx + 1.8f + fillW, by + 8.2f), 1.2f, 1.2f),
            fillBrush.Get());
    }
}

void IslandWindow::DrawCollapsedContent(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float alpha) {
    using Microsoft::WRL::ComPtr;
    const MediaState& media = m_ctx->Media().State();
    float cy = (rect.top + rect.bottom) * 0.5f;
    float rightLimit = m_hasBattery ? (rect.right - 66.0f) : (rect.right - 14.0f);

    // 苹果黑色灵动岛收起态始终使用纯净白字，清晰锐利
    D2D1_COLOR_F textColor = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f * alpha);

    ComPtr<ID2D1SolidColorBrush> textBrush;
    dc->CreateSolidColorBrush(textColor, &textBrush);

    // 新邮件实时通知胶囊（4.5 秒自动缩回）
    if (m_mailAlertActive) {
        ComPtr<ID2D1SolidColorBrush> mailAccent;
        dc->CreateSolidColorBrush(D2D1::ColorF(0.36f, 0.78f, 1.0f, 0.96f * alpha), &mailAccent);
        // 矢量信封图标
        D2D1_RECT_F envR = D2D1::RectF(rect.left + 14.0f, cy - 7.0f, rect.left + 32.0f, cy + 7.0f);
        if (mailAccent) {
            dc->DrawRoundedRectangle(D2D1::RoundedRect(envR, 2.5f, 2.5f), mailAccent.Get(), 1.4f);
            dc->DrawLine(D2D1::Point2F(envR.left + 1.0f, envR.top + 1.5f), D2D1::Point2F((envR.left + envR.right) * 0.5f, cy + 1.0f), mailAccent.Get(), 1.2f);
            dc->DrawLine(D2D1::Point2F(envR.right - 1.0f, envR.top + 1.5f), D2D1::Point2F((envR.left + envR.right) * 0.5f, cy + 1.0f), mailAccent.Get(), 1.2f);
        }
        std::wstring otp = ExtractVerificationCode(m_mailAlertItem.subject);
        std::wstring alertTxt = !otp.empty()
            ? (L"验证码 " + otp + L" · 点击一键复制  (" + m_mailAlertItem.from + L")")
            : (m_mailAlertItem.from + L" · " + m_mailAlertItem.subject);
        if (m_smallBoldFormat && textBrush) {
            dc->DrawTextW(alertTxt.c_str(), static_cast<UINT32>(alertTxt.size()), m_smallBoldFormat.Get(),
                          D2D1::RectF(rect.left + 40.0f, rect.top, rect.right - 14.0f, rect.bottom), textBrush.Get());
        }
        return;
    }

    // 番茄专注倒计时运行中：收起态直接展示简洁倒计时胶囊
    if (m_focusRunning) {
        ComPtr<ID2D1SolidColorBrush> focusDot;
        dc->CreateSolidColorBrush(
            m_focusBreakMode ? D2D1::ColorF(0.32f, 0.90f, 0.56f, 0.95f * alpha)
                             : D2D1::ColorF(1.0f, 0.62f, 0.28f, 0.96f * alpha),
            &focusDot);
        if (focusDot) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(rect.left + 16.0f, cy), 4.2f, 4.2f), focusDot.Get());
        }
        int mm = m_focusRemainSec / 60;
        int ss = m_focusRemainSec % 60;
        wchar_t fbuf[32]{};
        swprintf_s(fbuf, L"%s %02d:%02d", m_focusBreakMode ? L"休息" : L"专注", mm, ss);
        if (m_smallBoldFormat && textBrush) {
            dc->DrawTextW(fbuf, static_cast<UINT32>(wcslen(fbuf)), m_smallBoldFormat.Get(),
                          D2D1::RectF(rect.left + 28.0f, rect.top, rightLimit, rect.bottom), textBrush.Get());
        }
        if (m_hasBattery) {
            DrawBatteryBadge(dc, rect.right - 10.0f, cy, alpha);
        }
        return;
    }

    if (media.hasSession) {
        // 迷你圆角封面 (22x22)
        D2D1_RECT_F miniCover = D2D1::RectF(rect.left + 8.0f, cy - 11.0f, rect.left + 30.0f, cy + 11.0f);
        D2D1_ROUNDED_RECT miniRR = D2D1::RoundedRect(miniCover, 6.0f, 6.0f);
        if (media.coverBitmap) {
            ComPtr<ID2D1RoundedRectangleGeometry> cg;
            if (SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreateRoundedRectangleGeometry(miniRR, &cg))) {
                ComPtr<ID2D1Layer> lyr;
                if (SUCCEEDED(dc->CreateLayer(&lyr))) {
                    dc->PushLayer(D2D1::LayerParameters(miniCover, cg.Get()), lyr.Get());
                    dc->DrawBitmap(media.coverBitmap, miniCover, alpha, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                    dc->PopLayer();
                }
            }
        } else {
            ComPtr<ID2D1SolidColorBrush> dotBrush;
            dc->CreateSolidColorBrush(D2D1::ColorF(0.45f, 0.78f, 1.0f, 0.85f * alpha), &dotBrush);
            if (dotBrush) {
                dc->FillRoundedRectangle(miniRR, dotBrush.Get());
            }
        }

        // 播放状态指示：若启用陪伴精灵则展示迷你视角跟随精灵，否则保留原绿/灰状态点
        if (m_petEnabled) {
            DrawCompanionPet(dc, rightLimit - 10.0f, cy, 8.5f, alpha);
        } else {
            ComPtr<ID2D1SolidColorBrush> statusBrush;
            dc->CreateSolidColorBrush(
                media.isPlaying ? D2D1::ColorF(0.32f, 0.90f, 0.56f, 0.95f * alpha)
                                : D2D1::ColorF(0.80f, 0.84f, 0.90f, 0.55f * alpha),
                &statusBrush);
            if (statusBrush) {
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(rightLimit - 4.0f, cy), 3.2f, 3.2f), statusBrush.Get());
            }
        }

        if (m_smallBoldFormat && textBrush) {
            D2D1_RECT_F titleRect = D2D1::RectF(rect.left + 38.0f, rect.top, rightLimit - (m_petEnabled ? 24.0f : 14.0f), rect.bottom - 2.0f);
            // 收起态优先展示实时歌词（带平滑淡入），无歌词时优雅回退至歌名
            const std::wstring& displayTxt = !m_currentLyric.empty() ? m_currentLyric : media.title;
            ComPtr<ID2D1SolidColorBrush> lyricBrush;
            dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f * alpha * std::clamp(m_lyricFade.value, 0.0f, 1.0f)), &lyricBrush);
            dc->DrawTextW(displayTxt.c_str(), static_cast<UINT32>(displayTxt.size()),
                          m_smallBoldFormat.Get(), titleRect, lyricBrush ? lyricBrush.Get() : textBrush.Get());
        }

        // 收起态底部极细 2px 进度微光条（仅在播放器上报时间线时展示）
        if (media.hasTimeline && media.durationSec > 0.0) {
            float progress = std::clamp(static_cast<float>(m_ctx->Media().CurrentPositionSec() / media.durationSec), 0.0f, 1.0f);
            float barL = rect.left + 16.0f;
            float barR = rect.right - 16.0f;
            float barY = rect.bottom - 2.5f;
            ComPtr<ID2D1SolidColorBrush> trackB, fillB;
            dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f * alpha), &trackB);
            dc->CreateSolidColorBrush(D2D1::ColorF(0.45f, 0.85f, 1.0f, 0.92f * alpha), &fillB);
            if (trackB) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(barL, barY, barR, barY + 2.0f), 1.0f, 1.0f), trackB.Get());
            }
            if (fillB && progress > 0.002f) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(barL, barY, barL + (barR - barL) * progress, barY + 2.0f), 1.0f, 1.0f), fillB.Get());
            }
        }
    } else {
        // 极简态：左侧视角跟随虚拟陪伴精灵（替代原呼吸灯）+ 简洁时间
        if (m_petEnabled) {
            DrawCompanionPet(dc, rect.left + 19.0f, cy, 8.5f, alpha);
        } else {
            ComPtr<ID2D1SolidColorBrush> glowBrush;
            dc->CreateSolidColorBrush(D2D1::ColorF(0.48f, 0.82f, 1.0f, 0.88f * alpha), &glowBrush);
            if (glowBrush) {
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(rect.left + 18.0f, cy), 3.6f, 3.6f), glowBrush.Get());
            }
        }
        if (m_smallBoldFormat && textBrush) {
            D2D1_RECT_F timeRect = D2D1::RectF(rect.left + (m_petEnabled ? 35.0f : 30.0f), rect.top, rightLimit, rect.bottom);
            dc->DrawTextW(m_compactTimeText.c_str(), static_cast<UINT32>(m_compactTimeText.size()),
                          m_smallBoldFormat.Get(), timeRect, textBrush.Get());
        }
    }

    if (m_hasBattery) {
        DrawBatteryBadge(dc, rect.right - 10.0f, cy, alpha);
    }
}

void IslandWindow::DrawExpandedContent(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float alpha) {
    using Microsoft::WRL::ComPtr;

    // 展开态液态玻璃统一使用高对比度纯白文字，确保亮/暗壁纸均锐利清晰
    D2D1_COLOR_F primary = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f * alpha);
    D2D1_COLOR_F muted = D2D1::ColorF(0.88f, 0.93f, 1.0f, 0.76f * alpha);

    ComPtr<ID2D1SolidColorBrush> primaryBrush;
    ComPtr<ID2D1SolidColorBrush> mutedBrush;
    ComPtr<ID2D1SolidColorBrush> activeTabBg;
    ComPtr<ID2D1SolidColorBrush> subtleBg;
    dc->CreateSolidColorBrush(primary, &primaryBrush);
    dc->CreateSolidColorBrush(muted, &mutedBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f * alpha), &activeTabBg);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.11f * alpha), &subtleBg);

    // 顶部页签栏：iOS 26 风格液态滑动胶囊轨道（光标放上去即跟随滑动，停住 140ms 自动丝滑切换界面）
    static constexpr const wchar_t* kTabNames[6] = { L"总览", L"音乐", L"剪贴板", L"随手记", L"AI", L"邮件" };
    const float railLeft = rect.left + 10.0f;
    const float railTop = rect.top + 10.0f;
    const float railRight = railLeft + 6.0f * 62.0f - 2.0f;
    const float railBottom = rect.top + 40.0f;
    {
        ComPtr<ID2D1SolidColorBrush> railBg, railRim;
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.07f * alpha), &railBg);
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f * alpha), &railRim);
        D2D1_ROUNDED_RECT railRR = D2D1::RoundedRect(D2D1::RectF(railLeft, railTop, railRight, railBottom), 15.0f, 15.0f);
        if (railBg) {
            dc->FillRoundedRectangle(railRR, railBg.Get());
        }
        if (railRim) {
            dc->DrawRoundedRectangle(railRR, railRim.Get(), 0.9f);
        }

        // 光标跟随的液态折射滑动胶囊（带速度弹性拉伸）
        float stretch = std::clamp(std::abs(m_tabPillX.velocity) * 0.008f, 0.0f, 7.0f);
        float pillL = rect.left + 12.0f + m_tabPillX.value - stretch * 0.5f;
        float pillR = pillL + 56.0f + stretch;
        pillL = std::max(pillL, railLeft + 2.0f);
        pillR = std::min(pillR, railRight - 2.0f);
        D2D1_RECT_F pillRect = D2D1::RectF(pillL, rect.top + 12.0f, pillR, rect.top + 38.0f);
        D2D1_ROUNDED_RECT pillRR = D2D1::RoundedRect(pillRect, 13.0f, 13.0f);

        D2D1_GRADIENT_STOP pillStops[2]{
            { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.28f * alpha) },
            { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f * alpha) }
        };
        ComPtr<ID2D1GradientStopCollection> pillCol;
        if (SUCCEEDED(dc->CreateGradientStopCollection(pillStops, 2, &pillCol))) {
            ComPtr<ID2D1LinearGradientBrush> pillBr;
            if (SUCCEEDED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(pillRect.left, pillRect.top),
                                                        D2D1::Point2F(pillRect.left, pillRect.bottom)),
                    pillCol.Get(), &pillBr))) {
                dc->FillRoundedRectangle(pillRR, pillBr.Get());
            }
        }
        D2D1_GRADIENT_STOP rimStops[3]{
            { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.62f * alpha) },
            { 0.5f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.20f * alpha) },
            { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.36f * alpha) }
        };
        ComPtr<ID2D1GradientStopCollection> rimCol;
        if (SUCCEEDED(dc->CreateGradientStopCollection(rimStops, 3, &rimCol))) {
            ComPtr<ID2D1LinearGradientBrush> rimBr;
            if (SUCCEEDED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(pillRect.left, pillRect.top),
                                                        D2D1::Point2F(pillRect.left, pillRect.bottom)),
                    rimCol.Get(), &rimBr))) {
                dc->DrawRoundedRectangle(pillRR, rimBr.Get(), 1.0f);
            }
        }
    }

    const int highlightTab = (m_hoveredTab >= 0) ? m_hoveredTab : static_cast<int>(m_activeTab);
    for (int i = 0; i < 6; ++i) {
        D2D1_RECT_F tabR = D2D1::RectF(rect.left + 12.0f + i * 62.0f, rect.top + 12.0f,
                                       rect.left + 12.0f + i * 62.0f + 56.0f, rect.top + 38.0f);
        bool isActive = (highlightTab == i);
        if (m_centerSmallFormat) {
            dc->DrawTextW(kTabNames[i], static_cast<UINT32>(wcslen(kTabNames[i])),
                          m_centerSmallFormat.Get(), tabR, isActive ? primaryBrush.Get() : mutedBrush.Get());
        }
    }

    // 展开态顶部栏右侧放置陪伴精灵（位于页签与「固定」按钮之间）
    if (m_petEnabled) {
        DrawCompanionPet(dc, rect.right - 92.0f, rect.top + 25.0f, 10.5f, alpha);
    }

    // 固定开关按钮（右上角）
    D2D1_RECT_F pinR = D2D1::RectF(rect.right - 68.0f, rect.top + 12.0f, rect.right - 16.0f, rect.top + 38.0f);
    if (m_pinned && activeTabBg) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(pinR, 12.0f, 12.0f), activeTabBg.Get());
    } else if (PtInRectF(pinR, m_mouseDipX, m_mouseDipY) && subtleBg) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(pinR, 12.0f, 12.0f), subtleBg.Get());
    }
    const wchar_t* pinLabel = m_pinned ? L"已固定" : L"固定";
    if (m_centerSmallFormat) {
        dc->DrawTextW(pinLabel, static_cast<UINT32>(wcslen(pinLabel)),
                      m_centerSmallFormat.Get(), pinR, m_pinned ? primaryBrush.Get() : mutedBrush.Get());
    }

    // 分隔线
    ComPtr<ID2D1SolidColorBrush> divBrush;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, (m_isLightTheme ? 0.25f : 0.12f) * alpha), &divBrush);
    if (divBrush) {
        dc->DrawLine(D2D1::Point2F(rect.left + 16.0f, rect.top + 45.0f),
                     D2D1::Point2F(rect.right - 16.0f, rect.top + 45.0f),
                     divBrush.Get(), 0.8f);
    }

    D2D1_RECT_F contentRect = D2D1::RectF(rect.left + 16.0f, rect.top + 50.0f, rect.right - 16.0f, rect.bottom - 32.0f);
    const float tabAlpha = alpha * std::clamp(m_tabContentAlpha.value, 0.0f, 1.0f);
    switch (m_activeTab) {
    case Tab::Overview:
        DrawOverviewTab(dc, contentRect, tabAlpha);
        break;
    case Tab::Music:
        DrawMusicTab(dc, contentRect, tabAlpha);
        break;
    case Tab::Clipboard:
        DrawClipboardTab(dc, contentRect, tabAlpha);
        break;
    case Tab::Notes:
        DrawNotesTab(dc, contentRect, tabAlpha);
        break;
    case Tab::AiQuota:
        DrawAiQuotaTab(dc, contentRect, tabAlpha);
        break;
    case Tab::Mail:
        DrawMailTab(dc, contentRect, tabAlpha);
        break;
    }

    // 底部微状态栏：日期星期 + 一键打开「控制中心」/「设置」快捷胶囊
    if (divBrush) {
        dc->DrawLine(D2D1::Point2F(rect.left + 16.0f, rect.bottom - 28.0f),
                     D2D1::Point2F(rect.right - 16.0f, rect.bottom - 28.0f),
                     divBrush.Get(), 0.7f);
    }
    if (m_smallFormat && mutedBrush) {
        dc->DrawTextW(m_compactDateText.c_str(), static_cast<UINT32>(m_compactDateText.size()), m_smallFormat.Get(),
                      D2D1::RectF(rect.left + 18.0f, rect.bottom - 26.0f, rect.left + 180.0f, rect.bottom - 4.0f), mutedBrush.Get());
    }
    D2D1_RECT_F ccQuick = D2D1::RectF(rect.right - 134.0f, rect.bottom - 24.0f, rect.right - 72.0f, rect.bottom - 6.0f);
    D2D1_RECT_F setQuick = D2D1::RectF(rect.right - 66.0f, rect.bottom - 24.0f, rect.right - 16.0f, rect.bottom - 6.0f);
    if (subtleBg && activeTabBg) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(ccQuick, 9.0f, 9.0f),
                                 PtInRectF(ccQuick, m_mouseDipX, m_mouseDipY) ? activeTabBg.Get() : subtleBg.Get());
        dc->FillRoundedRectangle(D2D1::RoundedRect(setQuick, 9.0f, 9.0f),
                                 PtInRectF(setQuick, m_mouseDipX, m_mouseDipY) ? activeTabBg.Get() : subtleBg.Get());
    }
    if (m_centerSmallFormat && mutedBrush) {
        dc->DrawTextW(L"控制中心", 4, m_centerSmallFormat.Get(), ccQuick, mutedBrush.Get());
        dc->DrawTextW(L"设置", 2, m_centerSmallFormat.Get(), setQuick, mutedBrush.Get());
    }
}

void IslandWindow::DrawOverviewTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& contentRect, float alpha) {
    using Microsoft::WRL::ComPtr;
    if (!m_ctx) {
        return;
    }

    const float gap = 10.0f;
    const float halfW = (contentRect.right - contentRect.left - gap) * 0.5f;
    const float halfH = (contentRect.bottom - contentRect.top - gap) * 0.5f;

    D2D1_RECT_F cPerf = D2D1::RectF(contentRect.left, contentRect.top, contentRect.left + halfW, contentRect.top + halfH);
    D2D1_RECT_F cFocus = D2D1::RectF(cPerf.right + gap, contentRect.top, contentRect.right, contentRect.top + halfH);
    D2D1_RECT_F cHydr = D2D1::RectF(contentRect.left, cPerf.bottom + gap, contentRect.left + halfW, contentRect.bottom);
    D2D1_RECT_F cMedia = D2D1::RectF(cPerf.right + gap, cPerf.bottom + gap, contentRect.right, contentRect.bottom);

    ComPtr<ID2D1SolidColorBrush> cardBg, cardRim, fgB, mutedB, cyanB, mintB, amberB, trackB, btnBg, btnHov;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f * alpha), &cardBg);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f * alpha), &cardRim);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f * alpha), &fgB);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.84f, 0.90f, 1.0f, 0.68f * alpha), &mutedB);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.32f, 0.78f, 1.0f, 0.95f * alpha), &cyanB);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.32f, 0.90f, 0.56f, 0.95f * alpha), &mintB);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.64f, 0.28f, 0.96f * alpha), &amberB);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f * alpha), &trackB);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f * alpha), &btnBg);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.25f * alpha), &btnHov);

    auto drawCard = [&](const D2D1_RECT_F& r) {
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, 14.0f, 14.0f);
        if (cardBg) dc->FillRoundedRectangle(rr, cardBg.Get());
        if (cardRim) dc->DrawRoundedRectangle(rr, cardRim.Get(), 0.85f);
    };
    drawCard(cPerf);
    drawCard(cFocus);
    drawCard(cHydr);
    drawCard(cMedia);

    // 1. 左上卡：实时系统性能（CPU / 内存双圆弧仪表）
    auto drawRingGauge = [&](float cx, float cy, float r, float pct, ID2D1SolidColorBrush* col, const wchar_t* label) {
        if (trackB) {
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), trackB.Get(), 3.6f);
        }
        float ratio = std::clamp(pct / 100.0f, 0.02f, 0.995f);
        constexpr float kPi = 3.14159265f;
        float startAng = -kPi * 0.5f;
        float endAng = startAng + ratio * 2.0f * kPi;
        ComPtr<ID2D1PathGeometry> arcG;
        if (col && SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreatePathGeometry(&arcG))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(arcG->Open(&sink))) {
                sink->BeginFigure(D2D1::Point2F(cx + std::cos(startAng) * r, cy + std::sin(startAng) * r), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddArc(D2D1::ArcSegment(
                    D2D1::Point2F(cx + std::cos(endAng) * r, cy + std::sin(endAng) * r),
                    D2D1::SizeF(r, r), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                    ratio > 0.5f ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                dc->DrawGeometry(arcG.Get(), col, 3.6f);
            }
        }
        wchar_t pbuf[16]{};
        swprintf_s(pbuf, L"%d%%", static_cast<int>(std::lround(pct)));
        if (m_centerSmallFormat && fgB) {
            dc->DrawTextW(pbuf, static_cast<UINT32>(wcslen(pbuf)), m_centerSmallFormat.Get(),
                          D2D1::RectF(cx - r, cy - 9.0f, cx + r, cy + 9.0f), fgB.Get());
        }
        if (m_centerSmallFormat && mutedB) {
            dc->DrawTextW(label, static_cast<UINT32>(wcslen(label)), m_centerSmallFormat.Get(),
                          D2D1::RectF(cx - 28.0f, cy + r + 4.0f, cx + 28.0f, cy + r + 20.0f), mutedB.Get());
        }
    };

    if (m_smallBoldFormat && mutedB) {
        dc->DrawTextW(L"系统性能", 4, m_smallBoldFormat.Get(), D2D1::RectF(cPerf.left + 12.0f, cPerf.top + 6.0f, cPerf.right - 10.0f, cPerf.top + 22.0f), mutedB.Get());
    }
    drawRingGauge(cPerf.left + 52.0f, cPerf.top + 52.0f, 22.0f, m_cpuPercent, cyanB.Get(), L"CPU");
    drawRingGauge(cPerf.left + 126.0f, cPerf.top + 52.0f, 22.0f, m_ramPercent, mintB.Get(), L"内存");
    if (m_smallFormat && mutedB && m_ramTotalGb > 0.1f) {
        wchar_t rbuf[32]{};
        swprintf_s(rbuf, L"%.1f/%.0fG", m_ramUsedGb, m_ramTotalGb);
        dc->DrawTextW(rbuf, static_cast<UINT32>(wcslen(rbuf)), m_smallFormat.Get(),
                      D2D1::RectF(cPerf.left + 168.0f, cPerf.top + 42.0f, cPerf.right - 8.0f, cPerf.top + 64.0f), mutedB.Get());
    }

    // 2. 右上卡：快捷番茄专注钟（差异化功能）
    if (m_smallBoldFormat && mutedB) {
        const wchar_t* ftitle = m_focusBreakMode ? L"短休倒计时" : L"番茄专注钟";
        dc->DrawTextW(ftitle, static_cast<UINT32>(wcslen(ftitle)), m_smallBoldFormat.Get(),
                      D2D1::RectF(cFocus.left + 12.0f, cFocus.top + 6.0f, cFocus.right - 12.0f, cFocus.top + 22.0f),
                      m_focusRunning ? (m_focusBreakMode ? mintB.Get() : amberB.Get()) : mutedB.Get());
    }
    int fm = m_focusRemainSec / 60;
    int fs = m_focusRemainSec % 60;
    wchar_t tbuf[16]{};
    swprintf_s(tbuf, L"%02d:%02d", fm, fs);
    if (m_titleFormat && fgB) {
        dc->DrawTextW(tbuf, static_cast<UINT32>(wcslen(tbuf)), m_titleFormat.Get(),
                      D2D1::RectF(cFocus.left + 14.0f, cFocus.top + 26.0f, cFocus.left + 110.0f, cFocus.top + 56.0f), fgB.Get());
    }
    D2D1_RECT_F fStart = D2D1::RectF(cFocus.left + 12.0f, cFocus.bottom - 32.0f, cFocus.left + 90.0f, cFocus.bottom - 8.0f);
    D2D1_RECT_F fReset = D2D1::RectF(cFocus.left + 96.0f, cFocus.bottom - 32.0f, cFocus.left + 154.0f, cFocus.bottom - 8.0f);
    D2D1_RECT_F fMode = D2D1::RectF(cFocus.left + 160.0f, cFocus.bottom - 32.0f, cFocus.right - 10.0f, cFocus.bottom - 8.0f);
    auto drawMiniBtn = [&](const D2D1_RECT_F& r, const wchar_t* txt, bool active) {
        ID2D1SolidColorBrush* bg = active ? (m_focusBreakMode ? mintB.Get() : amberB.Get())
                                          : (PtInRectF(r, m_mouseDipX, m_mouseDipY) ? btnHov.Get() : btnBg.Get());
        if (bg) dc->FillRoundedRectangle(D2D1::RoundedRect(r, 9.0f, 9.0f), bg);
        if (m_centerSmallFormat && fgB) dc->DrawTextW(txt, static_cast<UINT32>(wcslen(txt)), m_centerSmallFormat.Get(), r, fgB.Get());
    };
    drawMiniBtn(fStart, m_focusRunning ? L"暂停" : L"开始专注", m_focusRunning);
    drawMiniBtn(fReset, L"重置", false);
    drawMiniBtn(fMode, m_focusBreakMode ? L"切专注" : L"切休息", false);

    // 3. 左下卡：今日活跃时长 + 3L 饮水进度（一键补水）
    if (m_smallBoldFormat && mutedB) {
        dc->DrawTextW(L"今日饮水 & 活跃", 9, m_smallBoldFormat.Get(),
                      D2D1::RectF(cHydr.left + 12.0f, cHydr.top + 6.0f, cHydr.right - 10.0f, cHydr.top + 22.0f), mutedB.Get());
    }
    const int ml = m_hydration.CurrentMl();
    const float hRatio = std::clamp(static_cast<float>(ml) / 3000.0f, 0.0f, 1.0f);
    wchar_t hbuf[48]{};
    swprintf_s(hbuf, L"%d / 3000 ml", ml);
    if (m_smallBoldFormat && fgB) {
        dc->DrawTextW(hbuf, static_cast<UINT32>(wcslen(hbuf)), m_smallBoldFormat.Get(),
                      D2D1::RectF(cHydr.left + 12.0f, cHydr.top + 26.0f, cHydr.right - 68.0f, cHydr.top + 46.0f), fgB.Get());
    }
    D2D1_RECT_F barR = D2D1::RectF(cHydr.left + 12.0f, cHydr.top + 52.0f, cHydr.right - 74.0f, cHydr.top + 60.0f);
    if (trackB) dc->FillRoundedRectangle(D2D1::RoundedRect(barR, 4.0f, 4.0f), trackB.Get());
    if (cyanB && hRatio > 0.01f) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(barR.left, barR.top, barR.left + (barR.right - barR.left) * hRatio, barR.bottom), 4.0f, 4.0f), cyanB.Get());
    }
    D2D1_RECT_F sipQuick = D2D1::RectF(cHydr.right - 66.0f, cHydr.top + 30.0f, cHydr.right - 10.0f, cHydr.top + 62.0f);
    drawMiniBtn(sipQuick, L"+1 口", false);
    if (m_smallFormat && mutedB) {
        uint64_t totalSec = m_ctx->ScreenTime().GetTodaySummary(1).totalSeconds;
        wchar_t sbuf[48]{};
        swprintf_s(sbuf, L"今日屏幕活跃：%llu 小时 %llu 分钟", totalSec / 3600ULL, (totalSec % 3600ULL) / 60ULL);
        dc->DrawTextW(sbuf, static_cast<UINT32>(wcslen(sbuf)), m_smallFormat.Get(),
                      D2D1::RectF(cHydr.left + 12.0f, cHydr.bottom - 24.0f, cHydr.right - 10.0f, cHydr.bottom - 6.0f), mutedB.Get());
    }

    // 4. 右下卡：快捷媒体播控
    const MediaState& media = m_ctx->Media().State();
    if (m_smallBoldFormat && mutedB) {
        dc->DrawTextW(media.hasSession ? L"正在播放" : L"媒体播控", 4, m_smallBoldFormat.Get(),
                      D2D1::RectF(cMedia.left + 12.0f, cMedia.top + 6.0f, cMedia.right - 10.0f, cMedia.top + 22.0f), mutedB.Get());
    }
    D2D1_RECT_F mCover = D2D1::RectF(cMedia.left + 12.0f, cMedia.top + 28.0f, cMedia.left + 58.0f, cMedia.top + 74.0f);
    if (media.coverBitmap) {
        dc->DrawBitmap(media.coverBitmap, mCover, alpha, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    } else if (trackB) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(mCover, 10.0f, 10.0f), trackB.Get());
    }
    std::wstring mTitle = media.hasSession ? (media.title.empty() ? L"未知曲目" : media.title) : L"暂无音乐播放";
    if (m_smallBoldFormat && fgB) {
        dc->DrawTextW(mTitle.c_str(), static_cast<UINT32>(mTitle.size()), m_smallBoldFormat.Get(),
                      D2D1::RectF(cMedia.left + 68.0f, cMedia.top + 28.0f, cMedia.right - 10.0f, cMedia.top + 48.0f), fgB.Get());
    }
    D2D1_RECT_F mPrev = D2D1::RectF(cMedia.left + 68.0f, cMedia.bottom - 34.0f, cMedia.left + 106.0f, cMedia.bottom - 10.0f);
    D2D1_RECT_F mPlay = D2D1::RectF(cMedia.left + 112.0f, cMedia.bottom - 34.0f, cMedia.left + 160.0f, cMedia.bottom - 10.0f);
    D2D1_RECT_F mNext = D2D1::RectF(cMedia.left + 166.0f, cMedia.bottom - 34.0f, cMedia.left + 204.0f, cMedia.bottom - 10.0f);
    drawMiniBtn(mPrev, L"⏮", false);
    drawMiniBtn(mPlay, media.isPlaying ? L"⏸" : L"▶", media.isPlaying);
    drawMiniBtn(mNext, L"⏭", false);
}

void IslandWindow::DrawMusicTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& contentRect, float alpha) {
    using Microsoft::WRL::ComPtr;
    const MediaState& media = m_ctx->Media().State();

    D2D1_RECT_F coverR = D2D1::RectF(contentRect.left + 4.0f, contentRect.top + 16.0f,
                                     contentRect.left + 112.0f, contentRect.top + 124.0f);
    D2D1_ROUNDED_RECT coverRR = D2D1::RoundedRect(coverR, 16.0f, 16.0f);

    if (media.coverBitmap) {
        ComPtr<ID2D1RoundedRectangleGeometry> cg;
        if (SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreateRoundedRectangleGeometry(coverRR, &cg))) {
            ComPtr<ID2D1Layer> lyr;
            if (SUCCEEDED(dc->CreateLayer(&lyr))) {
                dc->PushLayer(D2D1::LayerParameters(coverR, cg.Get()), lyr.Get());
                dc->DrawBitmap(media.coverBitmap, coverR, alpha, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                dc->PopLayer();
            }
        }
    } else {
        ComPtr<ID2D1SolidColorBrush> ph;
        dc->CreateSolidColorBrush(
            m_isLightTheme ? D2D1::ColorF(0.15f, 0.20f, 0.30f, 0.12f * alpha) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f * alpha),
            &ph);
        if (ph) {
            dc->FillRoundedRectangle(coverRR, ph.Get());
        }
    }

    D2D1_COLOR_F titleCol = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f * alpha);
    D2D1_COLOR_F subCol = D2D1::ColorF(0.88f, 0.93f, 1.0f, 0.78f * alpha);

    ComPtr<ID2D1SolidColorBrush> titleBrush;
    ComPtr<ID2D1SolidColorBrush> subBrush;
    dc->CreateSolidColorBrush(titleCol, &titleBrush);
    dc->CreateSolidColorBrush(subCol, &subBrush);

    if (m_titleFormat && titleBrush) {
        D2D1_RECT_F tr = D2D1::RectF(contentRect.left + 128.0f, contentRect.top + 22.0f, contentRect.right, contentRect.top + 48.0f);
        dc->DrawTextW(media.title.c_str(), static_cast<UINT32>(media.title.size()), m_titleFormat.Get(), tr, titleBrush.Get());
    }
    if (m_smallFormat && subBrush) {
        D2D1_RECT_F ar = D2D1::RectF(contentRect.left + 128.0f, contentRect.top + 46.0f, contentRect.right, contentRect.top + 66.0f);
        dc->DrawTextW(media.artist.c_str(), static_cast<UINT32>(media.artist.size()), m_smallFormat.Get(), ar, subBrush.Get());
    }
    // 展开页实时歌词行
    if (!m_currentLyric.empty() && m_smallBoldFormat) {
        ComPtr<ID2D1SolidColorBrush> lyricB;
        dc->CreateSolidColorBrush(D2D1::ColorF(0.62f, 0.90f, 1.0f, 0.94f * alpha * std::clamp(m_lyricFade.value, 0.0f, 1.0f)), &lyricB);
        if (lyricB) {
            D2D1_RECT_F lr = D2D1::RectF(contentRect.left + 128.0f, contentRect.top + 68.0f, contentRect.right, contentRect.top + 88.0f);
            dc->DrawTextW(m_currentLyric.c_str(), static_cast<UINT32>(m_currentLyric.size()), m_smallBoldFormat.Get(), lr, lyricB.Get());
        }
    }

    // 播放控制按钮
    ComPtr<ID2D1SolidColorBrush> btnBg;
    ComPtr<ID2D1SolidColorBrush> hoverBg;
    dc->CreateSolidColorBrush(
        m_isLightTheme ? D2D1::ColorF(0.10f, 0.15f, 0.25f, 0.14f * alpha) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f * alpha),
        &btnBg);
    dc->CreateSolidColorBrush(
        m_isLightTheme ? D2D1::ColorF(0.10f, 0.15f, 0.25f, 0.22f * alpha) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.28f * alpha),
        &hoverBg);

    auto drawTri = [&](D2D1_POINT_2F p1, D2D1_POINT_2F p2, D2D1_POINT_2F p3) {
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreatePathGeometry(&geo))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(&sink))) {
                sink->BeginFigure(p1, D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(p2);
                sink->AddLine(p3);
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                dc->FillGeometry(geo.Get(), media.hasSession ? titleBrush.Get() : subBrush.Get());
            }
        }
    };

    float btnY = contentRect.top + 96.0f;
    D2D1_RECT_F btns[3] = {
        D2D1::RectF(contentRect.left + 132.0f, btnY, contentRect.left + 168.0f, btnY + 36.0f),
        D2D1::RectF(contentRect.left + 186.0f, btnY, contentRect.left + 222.0f, btnY + 36.0f),
        D2D1::RectF(contentRect.left + 240.0f, btnY, contentRect.left + 276.0f, btnY + 36.0f)
    };

    for (int i = 0; i < 3; ++i) {
        float cx = (btns[i].left + btns[i].right) * 0.5f;
        float cy = (btns[i].top + btns[i].bottom) * 0.5f;
        bool hov = PtInRectF(btns[i], m_mouseDipX, m_mouseDipY);
        if (i == 1 && btnBg) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 18.0f, 18.0f), hov ? hoverBg.Get() : btnBg.Get());
        } else if (hov && hoverBg) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 17.0f, 17.0f), hoverBg.Get());
        }

        ID2D1Brush* fg = media.hasSession ? static_cast<ID2D1Brush*>(titleBrush.Get())
                                          : static_cast<ID2D1Brush*>(subBrush.Get());
        if (!fg) {
            continue;
        }
        if (i == 0) {
            dc->FillRectangle(D2D1::RectF(cx - 7.0f, cy - 5.5f, cx - 5.0f, cy + 5.5f), fg);
            drawTri(D2D1::Point2F(cx - 4.0f, cy), D2D1::Point2F(cx + 6.5f, cy - 6.0f), D2D1::Point2F(cx + 6.5f, cy + 6.0f));
        } else if (i == 2) {
            dc->FillRectangle(D2D1::RectF(cx + 5.0f, cy - 5.5f, cx + 7.0f, cy + 5.5f), fg);
            drawTri(D2D1::Point2F(cx + 4.0f, cy), D2D1::Point2F(cx - 6.5f, cy - 6.0f), D2D1::Point2F(cx - 6.5f, cy + 6.0f));
        } else {
            if (media.isPlaying) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 5.0f, cy - 6.5f, cx - 1.6f, cy + 6.5f), 1.2f, 1.2f), fg);
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + 1.6f, cy - 6.5f, cx + 5.0f, cy + 6.5f), 1.2f, 1.2f), fg);
            } else {
                drawTri(D2D1::Point2F(cx - 4.0f, cy - 7.0f), D2D1::Point2F(cx + 7.0f, cy), D2D1::Point2F(cx - 4.0f, cy + 7.0f));
            }
        }
    }

    // 底部可拖拽进度条（若播放器未上报时间线则优雅隐藏）
    if (media.hasTimeline && media.durationSec > 0.0) {
        double curSec = m_ctx->Media().CurrentPositionSec();
        float ratio = std::clamp(static_cast<float>(curSec / media.durationSec), 0.0f, 1.0f);
        D2D1_RECT_F bar = MusicSeekBarRect();
        float cy = (bar.top + bar.bottom) * 0.5f;
        float trackL = bar.left + 38.0f;
        float trackR = bar.right - 38.0f;

        auto fmtTime = [](double sec, wchar_t* buf, size_t n) {
            int total = std::max(0, static_cast<int>(sec));
            swprintf_s(buf, n, L"%d:%02d", total / 60, total % 60);
        };
        wchar_t curBuf[16]{}, durBuf[16]{};
        fmtTime(curSec, curBuf, ARRAYSIZE(curBuf));
        fmtTime(media.durationSec, durBuf, ARRAYSIZE(durBuf));

        if (m_smallFormat && subBrush) {
            dc->DrawTextW(curBuf, static_cast<UINT32>(wcslen(curBuf)), m_smallFormat.Get(),
                          D2D1::RectF(bar.left, bar.top, trackL - 4.0f, bar.bottom), subBrush.Get());
            dc->DrawTextW(durBuf, static_cast<UINT32>(wcslen(durBuf)), m_smallFormat.Get(),
                          D2D1::RectF(trackR + 6.0f, bar.top, bar.right, bar.bottom), subBrush.Get());
        }

        ComPtr<ID2D1SolidColorBrush> trackB, fillB;
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f * alpha), &trackB);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.45f, 0.85f, 1.0f, 0.94f * alpha), &fillB);
        if (trackB) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(trackL, cy - 2.5f, trackR, cy + 2.5f), 2.5f, 2.5f), trackB.Get());
        }
        float knobX = trackL + (trackR - trackL) * ratio;
        if (fillB) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(trackL, cy - 2.5f, std::max(knobX, trackL + 4.0f), cy + 2.5f), 2.5f, 2.5f), fillB.Get());
        }
        if (titleBrush) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, cy), 5.0f, 5.0f), titleBrush.Get());
        }
    }
}

void IslandWindow::DrawClipboardTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& contentRect, float alpha) {
    using Microsoft::WRL::ComPtr;

    // 顶部页签、剪贴板、随手记高对比文字色
    D2D1_COLOR_F fg = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f * alpha);
    D2D1_COLOR_F muted = D2D1::ColorF(0.88f, 0.93f, 1.0f, 0.74f * alpha);

    ComPtr<ID2D1SolidColorBrush> fgBrush;
    ComPtr<ID2D1SolidColorBrush> mutedBrush;
    ComPtr<ID2D1SolidColorBrush> pillBrush;
    ComPtr<ID2D1SolidColorBrush> hoverRowBrush;
    ComPtr<ID2D1SolidColorBrush> toastBrush;
    dc->CreateSolidColorBrush(fg, &fgBrush);
    dc->CreateSolidColorBrush(muted, &mutedBrush);
    dc->CreateSolidColorBrush(
        m_isLightTheme ? D2D1::ColorF(0.10f, 0.16f, 0.28f, 0.10f * alpha) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f * alpha),
        &pillBrush);
    dc->CreateSolidColorBrush(
        m_isLightTheme ? D2D1::ColorF(0.10f, 0.16f, 0.28f, 0.15f * alpha) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f * alpha),
        &hoverRowBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.32f, 0.88f, 0.58f, 0.95f * alpha), &toastBrush);

    // 顶部操作栏：暂停记录 + 清空 + Toast 提示
    D2D1_RECT_F pauseR = D2D1::RectF(contentRect.left, contentRect.top, contentRect.left + 74.0f, contentRect.top + 24.0f);
    D2D1_RECT_F clearR = D2D1::RectF(contentRect.left + 82.0f, contentRect.top, contentRect.left + 134.0f, contentRect.top + 24.0f);

    if (pillBrush) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(pauseR, 8.0f, 8.0f), pillBrush.Get());
        dc->FillRoundedRectangle(D2D1::RoundedRect(clearR, 8.0f, 8.0f), pillBrush.Get());
    }
    if (m_centerSmallFormat) {
        const wchar_t* pTxt = m_clipboard.IsPaused() ? L"恢复记录" : L"暂停记录";
        dc->DrawTextW(pTxt, static_cast<UINT32>(wcslen(pTxt)), m_centerSmallFormat.Get(), pauseR, fgBrush.Get());
        dc->DrawTextW(L"清空", 2, m_centerSmallFormat.Get(), clearR, mutedBrush.Get());
    }
    if (!m_toastText.empty() && m_smallBoldFormat && toastBrush) {
        D2D1_RECT_F tr = D2D1::RectF(contentRect.left + 146.0f, contentRect.top, contentRect.right, contentRect.top + 24.0f);
        dc->DrawTextW(m_toastText.c_str(), static_cast<UINT32>(m_toastText.size()), m_smallBoldFormat.Get(), tr, toastBrush.Get());
    }

    const auto& items = m_clipboard.Items();
    if (items.empty()) {
        if (m_centerSmallFormat && mutedBrush) {
            D2D1_RECT_F emptyR = D2D1::RectF(contentRect.left, contentRect.top + 40.0f, contentRect.right, contentRect.bottom);
            const wchar_t* emptyMsg = L"暂无剪贴板记录，复制任意文本即可自动收录";
            dc->DrawTextW(emptyMsg, static_cast<UINT32>(wcslen(emptyMsg)), m_centerSmallFormat.Get(), emptyR, mutedBrush.Get());
        }
        return;
    }

    constexpr int kVisibleRows = 4;
    constexpr float kRowH = 32.0f;
    int maxScroll = std::max(0, static_cast<int>(items.size()) - kVisibleRows);
    m_clipScroll = std::clamp(m_clipScroll, 0, maxScroll);

    for (int row = 0; row < kVisibleRows; ++row) {
        size_t idx = static_cast<size_t>(m_clipScroll + row);
        if (idx >= items.size()) {
            break;
        }
        float y = contentRect.top + 32.0f + row * (kRowH + 4.0f);
        D2D1_RECT_F rowR = D2D1::RectF(contentRect.left, y, contentRect.right, y + kRowH);
        D2D1_RECT_F delR = D2D1::RectF(rowR.right - 26.0f, y + 4.0f, rowR.right - 4.0f, y + kRowH - 4.0f);

        bool hov = PtInRectF(rowR, m_mouseDipX, m_mouseDipY);
        if (hov && hoverRowBrush) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(rowR, 8.0f, 8.0f), hoverRowBrush.Get());
        } else if (pillBrush) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(rowR, 8.0f, 8.0f), pillBrush.Get());
        }

        std::wstring line = FlattenSingleLine(items[idx]);
        if (m_smallFormat && fgBrush) {
            D2D1_RECT_F textR = D2D1::RectF(rowR.left + 10.0f, rowR.top, delR.left - 4.0f, rowR.bottom);
            dc->DrawTextW(line.c_str(), static_cast<UINT32>(line.size()), m_smallFormat.Get(), textR, fgBrush.Get());
        }
        if (m_centerSmallFormat && mutedBrush) {
            dc->DrawTextW(L"×", 1, m_centerSmallFormat.Get(), delR,
                          PtInRectF(delR, m_mouseDipX, m_mouseDipY) ? fgBrush.Get() : mutedBrush.Get());
        }
    }
}

void IslandWindow::DrawNotesTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& contentRect, float alpha) {
    using Microsoft::WRL::ComPtr;

    D2D1_COLOR_F fg = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f * alpha);
    D2D1_COLOR_F muted = D2D1::ColorF(0.88f, 0.93f, 1.0f, 0.72f * alpha);

    ComPtr<ID2D1SolidColorBrush> fgBrush;
    ComPtr<ID2D1SolidColorBrush> mutedBrush;
    ComPtr<ID2D1SolidColorBrush> boxBrush;
    ComPtr<ID2D1SolidColorBrush> borderBrush;
    ComPtr<ID2D1SolidColorBrush> accentBrush;
    dc->CreateSolidColorBrush(fg, &fgBrush);
    dc->CreateSolidColorBrush(muted, &mutedBrush);
    dc->CreateSolidColorBrush(
        m_isLightTheme ? D2D1::ColorF(0.10f, 0.16f, 0.28f, 0.10f * alpha) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.11f * alpha),
        &boxBrush);
    dc->CreateSolidColorBrush(
        m_inputFocused ? D2D1::ColorF(0.45f, 0.78f, 1.0f, 0.85f * alpha)
                       : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f * alpha),
        &borderBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.35f, 0.86f, 0.58f, 0.92f * alpha), &accentBrush);

    // 顶部输入框 + 添加按钮
    D2D1_RECT_F inputR = D2D1::RectF(contentRect.left, contentRect.top, contentRect.right - 40.0f, contentRect.top + 30.0f);
    D2D1_RECT_F addR = D2D1::RectF(contentRect.right - 34.0f, contentRect.top, contentRect.right, contentRect.top + 30.0f);

    if (boxBrush) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(inputR, 9.0f, 9.0f), boxBrush.Get());
        dc->FillRoundedRectangle(D2D1::RoundedRect(addR, 9.0f, 9.0f), boxBrush.Get());
    }
    if (borderBrush) {
        dc->DrawRoundedRectangle(D2D1::RoundedRect(inputR, 9.0f, 9.0f), borderBrush.Get(), m_inputFocused ? 1.3f : 0.8f);
    }

    if (m_smallFormat) {
        D2D1_RECT_F textR = D2D1::RectF(inputR.left + 10.0f, inputR.top, inputR.right - 8.0f, inputR.bottom);
        if (m_noteInput.empty() && !m_inputFocused) {
            const wchar_t* ph = L"点击输入随手记 / 待办，按 Enter 添加...";
            dc->DrawTextW(ph, static_cast<UINT32>(wcslen(ph)), m_smallFormat.Get(), textR, mutedBrush.Get());
        } else {
            std::wstring display = m_noteInput;
            if (m_inputFocused) {
                display.push_back(L'|');
            }
            dc->DrawTextW(display.c_str(), static_cast<UINT32>(display.size()), m_smallFormat.Get(), textR, fgBrush.Get());
        }
    }
    if (m_centerSmallFormat && fgBrush) {
        dc->DrawTextW(L"+", 1, m_centerSmallFormat.Get(), addR, fgBrush.Get());
    }

    const auto& items = m_notes.Items();
    if (items.empty()) {
        if (m_centerSmallFormat && mutedBrush) {
            D2D1_RECT_F emptyR = D2D1::RectF(contentRect.left, contentRect.top + 42.0f, contentRect.right, contentRect.bottom);
            const wchar_t* emptyMsg = L"暂无便签条目";
            dc->DrawTextW(emptyMsg, static_cast<UINT32>(wcslen(emptyMsg)), m_centerSmallFormat.Get(), emptyR, mutedBrush.Get());
        }
        return;
    }

    constexpr int kVisibleRows = 4;
    constexpr float kRowH = 30.0f;
    int maxScroll = std::max(0, static_cast<int>(items.size()) - kVisibleRows);
    m_noteScroll = std::clamp(m_noteScroll, 0, maxScroll);

    for (int row = 0; row < kVisibleRows; ++row) {
        size_t idx = static_cast<size_t>(m_noteScroll + row);
        if (idx >= items.size()) {
            break;
        }
        float y = contentRect.top + 38.0f + row * (kRowH + 4.0f);
        D2D1_RECT_F rowR = D2D1::RectF(contentRect.left, y, contentRect.right, y + kRowH);
        D2D1_RECT_F delR = D2D1::RectF(rowR.right - 26.0f, y + 3.0f, rowR.right - 4.0f, y + kRowH - 3.0f);

        if (boxBrush) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(rowR, 8.0f, 8.0f), boxBrush.Get());
        }

        // 勾选圆圈
        float checkX = rowR.left + 15.0f;
        float checkY = (rowR.top + rowR.bottom) * 0.5f;
        if (items[idx].done && accentBrush) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(checkX, checkY), 6.0f, 6.0f), accentBrush.Get());
        } else if (mutedBrush) {
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(checkX, checkY), 5.5f, 5.5f), mutedBrush.Get(), 1.2f);
        }

        if (m_smallFormat) {
            D2D1_RECT_F textR = D2D1::RectF(rowR.left + 28.0f, rowR.top, delR.left - 4.0f, rowR.bottom);
            dc->DrawTextW(items[idx].text.c_str(), static_cast<UINT32>(items[idx].text.size()),
                          m_smallFormat.Get(), textR, items[idx].done ? mutedBrush.Get() : fgBrush.Get());
            if (items[idx].done && mutedBrush) {
                float strikeW = std::min(static_cast<float>(items[idx].text.size()) * 11.0f, textR.right - textR.left);
                dc->DrawLine(D2D1::Point2F(textR.left, checkY), D2D1::Point2F(textR.left + strikeW, checkY), mutedBrush.Get(), 1.0f);
            }
        }
        if (m_centerSmallFormat && mutedBrush) {
            dc->DrawTextW(L"×", 1, m_centerSmallFormat.Get(), delR,
                          PtInRectF(delR, m_mouseDipX, m_mouseDipY) ? fgBrush.Get() : mutedBrush.Get());
        }
    }
}

void IslandWindow::DrawStatsAndHydrationTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& contentRect, float alpha) {
    using Microsoft::WRL::ComPtr;
    if (!m_ctx) {
        return;
    }

    ComPtr<ID2D1SolidColorBrush> fgB, mutedB, cardB, accentB, aquaB, aquaGlowB, okB;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f * alpha), &fgB);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.86f, 0.92f, 1.0f, 0.72f * alpha), &mutedB);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.11f * alpha), &cardB);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.38f, 0.76f, 1.0f, 0.88f * alpha), &accentB);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.24f, 0.82f, 0.98f, 0.86f * alpha), &aquaB);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.55f, 0.95f, 1.0f, 0.42f * alpha), &aquaGlowB);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.32f, 0.92f, 0.58f, 0.95f * alpha), &okB);

    float splitX = contentRect.left + (contentRect.right - contentRect.left) * 0.54f;

    // ── 左栏：今日屏幕使用时间（零轮询事件驱动统计）──
    auto fmtDur = [](uint64_t sec, wchar_t* buf, size_t n) {
        uint64_t h = sec / 3600;
        uint64_t m = (sec % 3600) / 60;
        if (h > 0) {
            swprintf_s(buf, n, L"%lluh %llum", static_cast<unsigned long long>(h), static_cast<unsigned long long>(m));
        } else if (m > 0) {
            swprintf_s(buf, n, L"%llum", static_cast<unsigned long long>(m));
        } else {
            swprintf_s(buf, n, L"%llus", static_cast<unsigned long long>(sec));
        }
    };

    ScreenTimeSummary st = m_ctx->ScreenTime().GetTodaySummary(5);
    wchar_t totalBuf[32]{};
    fmtDur(st.totalSeconds, totalBuf, ARRAYSIZE(totalBuf));
    std::wstring stHeader = L"今日屏幕  " + std::wstring(totalBuf);
    if (m_smallBoldFormat && fgB) {
        dc->DrawTextW(stHeader.c_str(), static_cast<UINT32>(stHeader.size()), m_smallBoldFormat.Get(),
                      D2D1::RectF(contentRect.left, contentRect.top, splitX - 10.0f, contentRect.top + 22.0f), fgB.Get());
    }

    if (st.topApps.empty()) {
        if (m_smallFormat && mutedB) {
            const wchar_t* tip = L"切换应用后自动记录耗时";
            dc->DrawTextW(tip, static_cast<UINT32>(wcslen(tip)), m_smallFormat.Get(),
                          D2D1::RectF(contentRect.left, contentRect.top + 48.0f, splitX - 10.0f, contentRect.top + 72.0f), mutedB.Get());
        }
    } else {
        uint64_t maxSec = std::max<uint64_t>(st.topApps[0].seconds, 1);
        for (size_t i = 0; i < st.topApps.size() && i < 5; ++i) {
            float y = contentRect.top + 28.0f + static_cast<float>(i) * 32.0f;
            float rowR = splitX - 12.0f;
            wchar_t durBuf[24]{};
            fmtDur(st.topApps[i].seconds, durBuf, ARRAYSIZE(durBuf));

            if (m_smallFormat && fgB && mutedB) {
                dc->DrawTextW(st.topApps[i].appName.c_str(), static_cast<UINT32>(st.topApps[i].appName.size()),
                              m_smallFormat.Get(), D2D1::RectF(contentRect.left, y, rowR - 46.0f, y + 18.0f), fgB.Get());
                dc->DrawTextW(durBuf, static_cast<UINT32>(wcslen(durBuf)),
                              m_smallFormat.Get(), D2D1::RectF(rowR - 44.0f, y, rowR, y + 18.0f), mutedB.Get());
            }
            // 横向液态胶囊进度条
            D2D1_RECT_F track = D2D1::RectF(contentRect.left, y + 20.0f, rowR, y + 25.0f);
            if (cardB) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(track, 2.5f, 2.5f), cardB.Get());
            }
            float ratio = std::clamp(static_cast<float>(st.topApps[i].seconds) / static_cast<float>(maxSec), 0.06f, 1.0f);
            if (accentB) {
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(track.left, track.top, track.left + (track.right - track.left) * ratio, track.bottom), 2.5f, 2.5f),
                    accentB.Get());
            }
        }
    }

    // 中间微弱竖线分隔
    if (cardB) {
        dc->DrawLine(D2D1::Point2F(splitX, contentRect.top + 4.0f),
                     D2D1::Point2F(splitX, contentRect.bottom - 4.0f), cardB.Get(), 0.8f);
    }

    // ── 右栏：每日 3L「喝大水」极简打卡（双液态玻璃水桶 + 阻尼弹簧液面）──
    m_hydration.EnsureToday();
    float rightL = splitX + 14.0f;
    float rightR = contentRect.right;

    wchar_t hydroBuf[48]{};
    swprintf_s(hydroBuf, L"喝大水  %d / %d ml", m_hydration.CurrentMl(), HydrationStore::kDailyGoalMl);
    if (m_smallBoldFormat && fgB) {
        dc->DrawTextW(hydroBuf, static_cast<UINT32>(wcslen(hydroBuf)), m_smallBoldFormat.Get(),
                      D2D1::RectF(rightL, contentRect.top, rightR, contentRect.top + 22.0f), fgB.Get());
    }

    // 绘制两只精致的液态玻璃水桶（桶1: 0~1500ml, 桶2: 1500~3000ml）
    auto drawBucket = [&](float x, float fill01, const wchar_t* label) {
        constexpr float bw = 64.0f;
        constexpr float bh = 104.0f;
        float topY = contentRect.top + 30.0f;
        D2D1_RECT_F bRect = D2D1::RectF(x, topY, x + bw, topY + bh);
        D2D1_ROUNDED_RECT bRR = D2D1::RoundedRect(bRect, 14.0f, 14.0f);

        if (cardB) {
            dc->FillRoundedRectangle(bRR, cardB.Get());
        }

        float f = std::clamp(fill01, 0.0f, 1.0f);
        if (f > 0.01f && aquaB) {
            ComPtr<ID2D1RoundedRectangleGeometry> cg;
            if (SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreateRoundedRectangleGeometry(bRR, &cg))) {
                ComPtr<ID2D1Layer> lyr;
                if (SUCCEEDED(dc->CreateLayer(&lyr))) {
                    dc->PushLayer(D2D1::LayerParameters(bRect, cg.Get()), lyr.Get());
                    float waterTop = bRect.bottom - bh * f;
                    dc->FillRectangle(D2D1::RectF(bRect.left, waterTop, bRect.right, bRect.bottom), aquaB.Get());
                    // 液面高光弧线
                    if (aquaGlowB) {
                        dc->FillRectangle(D2D1::RectF(bRect.left, waterTop, bRect.right, waterTop + 3.0f), aquaGlowB.Get());
                    }
                    dc->PopLayer();
                }
            }
        }

        // 桶身玻璃高光描边（满桶点亮微光绿边）
        bool full = (f >= 0.995f);
        ComPtr<ID2D1SolidColorBrush> rimB;
        dc->CreateSolidColorBrush(
            full ? D2D1::ColorF(0.35f, 0.95f, 0.65f, 0.85f * alpha)
                 : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.35f * alpha),
            &rimB);
        if (rimB) {
            dc->DrawRoundedRectangle(bRR, rimB.Get(), full ? 1.5f : 1.0f);
        }

        if (m_centerSmallFormat) {
            const wchar_t* tag = full ? L"✓ 1.5L" : label;
            dc->DrawTextW(tag, static_cast<UINT32>(wcslen(tag)), m_centerSmallFormat.Get(),
                          D2D1::RectF(bRect.left, bRect.bottom - 26.0f, bRect.right, bRect.bottom - 4.0f),
                          full ? okB.Get() : fgB.Get());
        }
    };

    float bucketAreaW = rightR - rightL;
    float gap = 14.0f;
    float startX = rightL + std::max(0.0f, (bucketAreaW - (64.0f * 2.0f + gap)) * 0.5f);
    drawBucket(startX, m_bucket1Fill.value, L"桶 1");
    drawBucket(startX + 64.0f + gap, m_bucket2Fill.value, L"桶 2");

    // 底部操作按钮：+150ml 喝一口 + -150 撤销
    float btnTop = contentRect.bottom - 34.0f;
    D2D1_RECT_F sipBtn = D2D1::RectF(rightL, btnTop, rightR - 50.0f, contentRect.bottom - 4.0f);
    D2D1_RECT_F undoBtn = D2D1::RectF(rightR - 44.0f, btnTop, rightR, contentRect.bottom - 4.0f);

    if (aquaB) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(sipBtn, 11.0f, 11.0f),
                                 PtInRectF(sipBtn, m_mouseDipX, m_mouseDipY) ? aquaGlowB.Get() : aquaB.Get());
    }
    if (cardB) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(undoBtn, 11.0f, 11.0f), cardB.Get());
    }
    if (m_centerSmallFormat && fgB && mutedB) {
        const wchar_t* sipTxt = L"+150ml 喝一口";
        dc->DrawTextW(sipTxt, static_cast<UINT32>(wcslen(sipTxt)), m_centerSmallFormat.Get(), sipBtn, fgB.Get());
        dc->DrawTextW(L"-150", 4, m_centerSmallFormat.Get(), undoBtn, mutedB.Get());
    }
}

void IslandWindow::DrawAiQuotaTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& contentRect, float alpha) {
    using Microsoft::WRL::ComPtr;
    if (!m_ctx) {
        return;
    }

    ComPtr<ID2D1SolidColorBrush> fgB, mutedB, cardB, accentB, warnB;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f * alpha), &fgB);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.86f, 0.92f, 1.0f, 0.72f * alpha), &mutedB);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.11f * alpha), &cardB);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.36f, 0.78f, 1.0f, 0.90f * alpha), &accentB);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.56f, 0.34f, 0.94f * alpha), &warnB);

    D2D1_RECT_F refreshBtn = D2D1::RectF(contentRect.left, contentRect.top, contentRect.left + 68.0f, contentRect.top + 24.0f);
    D2D1_RECT_F manageBtn = D2D1::RectF(contentRect.left + 76.0f, contentRect.top, contentRect.left + 152.0f, contentRect.top + 24.0f);
    if (cardB) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(refreshBtn, 8.0f, 8.0f), cardB.Get());
        dc->FillRoundedRectangle(D2D1::RoundedRect(manageBtn, 8.0f, 8.0f), cardB.Get());
    }
    if (m_centerSmallFormat && fgB && mutedB) {
        dc->DrawTextW(L"立即刷新", 4, m_centerSmallFormat.Get(), refreshBtn, fgB.Get());
        dc->DrawTextW(L"添加账号", 4, m_centerSmallFormat.Get(), manageBtn, mutedB.Get());
    }

    auto list = m_ctx->Quota().Snapshots();
    if (list.empty()) {
        if (m_centerSmallFormat && mutedB) {
            const wchar_t* msg = L"未配置 AI 账号（0 后台网络开销），点击「添加账号」或前往设置中心绑定";
            dc->DrawTextW(msg, static_cast<UINT32>(wcslen(msg)), m_centerSmallFormat.Get(),
                          D2D1::RectF(contentRect.left, contentRect.top + 54.0f, contentRect.right, contentRect.bottom), mutedB.Get());
        }
        return;
    }

    constexpr int kVis = 3;
    constexpr float kCardH = 50.0f;
    int maxScroll = std::max(0, static_cast<int>(list.size()) - kVis);
    m_aiScroll = std::clamp(m_aiScroll, 0, maxScroll);

    for (int row = 0; row < kVis; ++row) {
        size_t idx = static_cast<size_t>(m_aiScroll + row);
        if (idx >= list.size()) {
            break;
        }
        const auto& st = list[idx];
        float y = contentRect.top + 32.0f + row * (kCardH + 6.0f);
        D2D1_RECT_F r = D2D1::RectF(contentRect.left, y, contentRect.right, y + kCardH);
        if (cardB) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(r, 11.0f, 11.0f), cardB.Get());
        }

        if (m_smallBoldFormat && fgB) {
            dc->DrawTextW(st.name.c_str(), static_cast<UINT32>(st.name.size()), m_smallBoldFormat.Get(),
                          D2D1::RectF(r.left + 12.0f, r.top + 4.0f, r.left + 170.0f, r.top + 24.0f), fgB.Get());
        }

        wchar_t valBuf[96]{};
        if (st.ok) {
            swprintf_s(valBuf, L"剩 %.2f%s / 共 %.2f%s  (%d%%)  %s",
                       st.remaining, st.unit.c_str(), st.limit, st.unit.c_str(),
                       static_cast<int>(std::lround(st.remainRatio * 100.0f)), st.updatedTimeText.c_str());
        } else {
            swprintf_s(valBuf, L"%s  %s", st.errorText.c_str(), st.updatedTimeText.c_str());
        }
        if (m_smallFormat && mutedB) {
            dc->DrawTextW(valBuf, static_cast<UINT32>(wcslen(valBuf)), m_smallFormat.Get(),
                          D2D1::RectF(r.left + 172.0f, r.top + 4.0f, r.right - 10.0f, r.top + 24.0f), mutedB.Get());
        }

        D2D1_RECT_F track = D2D1::RectF(r.left + 12.0f, r.bottom - 14.0f, r.right - 12.0f, r.bottom - 7.0f);
        if (cardB) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(track, 3.5f, 3.5f), cardB.Get());
        }
        bool lowWarn = (st.ok && st.remainRatio < 0.15f);
        ID2D1Brush* fillBrush = lowWarn ? static_cast<ID2D1Brush*>(warnB.Get()) : static_cast<ID2D1Brush*>(accentB.Get());
        if (fillBrush && st.ok) {
            float fw = std::max(6.0f, (track.right - track.left) * std::clamp(st.remainRatio, 0.0f, 1.0f));
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(track.left, track.top, track.left + fw, track.bottom), 3.5f, 3.5f), fillBrush);
        }
    }
}

void IslandWindow::DrawMailTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& contentRect, float alpha) {
    using Microsoft::WRL::ComPtr;
    if (!m_ctx) {
        return;
    }

    ComPtr<ID2D1SolidColorBrush> fgB, mutedB, cardB, hoverB, accentB;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f * alpha), &fgB);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.86f, 0.92f, 1.0f, 0.72f * alpha), &mutedB);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.11f * alpha), &cardB);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f * alpha), &hoverB);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.36f, 0.78f, 1.0f, 0.92f * alpha), &accentB);

    D2D1_RECT_F refreshBtn = D2D1::RectF(contentRect.left, contentRect.top, contentRect.left + 68.0f, contentRect.top + 24.0f);
    D2D1_RECT_F bindBtn = D2D1::RectF(contentRect.left + 76.0f, contentRect.top, contentRect.left + 152.0f, contentRect.top + 24.0f);
    if (cardB) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(refreshBtn, 8.0f, 8.0f), cardB.Get());
        dc->FillRoundedRectangle(D2D1::RoundedRect(bindBtn, 8.0f, 8.0f), cardB.Get());
    }
    if (m_centerSmallFormat && fgB && mutedB) {
        dc->DrawTextW(L"检查新件", 4, m_centerSmallFormat.Get(), refreshBtn, fgB.Get());
        dc->DrawTextW(L"绑定邮箱", 4, m_centerSmallFormat.Get(), bindBtn, mutedB.Get());
    }

    std::wstring err = m_ctx->Mail().LastError();
    if (!err.empty() && m_smallFormat && mutedB) {
        dc->DrawTextW(err.c_str(), static_cast<UINT32>(err.size()), m_smallFormat.Get(),
                      D2D1::RectF(contentRect.left + 162.0f, contentRect.top, contentRect.right, contentRect.top + 24.0f), mutedB.Get());
    }

    auto mails = m_ctx->Mail().UnreadHeaders();
    if (mails.empty()) {
        if (m_centerSmallFormat && mutedB) {
            const wchar_t* msg = m_ctx->ConfigMgr().Config().mailAccounts.empty()
                ? L"未绑定邮箱（0 后台网络开销），支持 QQ / Gmail / Outlook"
                : L"收件箱暂无未读邮件";
            dc->DrawTextW(msg, static_cast<UINT32>(wcslen(msg)), m_centerSmallFormat.Get(),
                          D2D1::RectF(contentRect.left, contentRect.top + 54.0f, contentRect.right, contentRect.bottom), mutedB.Get());
        }
        return;
    }

    constexpr int kVis = 4;
    constexpr float kRowH = 38.0f;
    int maxScroll = std::max(0, static_cast<int>(mails.size()) - kVis);
    m_mailScroll = std::clamp(m_mailScroll, 0, maxScroll);

    for (int row = 0; row < kVis; ++row) {
        size_t idx = static_cast<size_t>(m_mailScroll + row);
        if (idx >= mails.size()) {
            break;
        }
        const auto& m = mails[idx];
        float y = contentRect.top + 32.0f + row * (kRowH + 4.0f);
        D2D1_RECT_F r = D2D1::RectF(contentRect.left, y, contentRect.right, y + kRowH);
        bool hov = PtInRectF(r, m_mouseDipX, m_mouseDipY);
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 9.0f, 9.0f), hov ? hoverB.Get() : cardB.Get());
        if (accentB) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(r.left + 12.0f, (r.top + r.bottom) * 0.5f), 3.2f, 3.2f), accentB.Get());
        }
        std::wstring otp = ExtractVerificationCode(m.subject);
        float textRight = otp.empty() ? (r.right - 10.0f) : (r.right - 122.0f);
        if (m_smallBoldFormat && fgB) {
            dc->DrawTextW(m.subject.c_str(), static_cast<UINT32>(m.subject.size()), m_smallBoldFormat.Get(),
                          D2D1::RectF(r.left + 22.0f, r.top + 2.0f, textRight, r.top + 20.0f), fgB.Get());
        }
        if (m_smallFormat && mutedB) {
            std::wstring sub = m.from + L"  ·  " + m.accountLabel;
            dc->DrawTextW(sub.c_str(), static_cast<UINT32>(sub.size()), m_smallFormat.Get(),
                          D2D1::RectF(r.left + 22.0f, r.top + 19.0f, textRight, r.bottom - 2.0f), mutedB.Get());
        }
        if (!otp.empty()) {
            D2D1_RECT_F otpR = D2D1::RectF(r.right - 116.0f, r.top + 6.0f, r.right - 8.0f, r.bottom - 6.0f);
            ComPtr<ID2D1SolidColorBrush> otpBg;
            dc->CreateSolidColorBrush(D2D1::ColorF(0.24f, 0.82f, 0.56f, 0.28f * alpha), &otpBg);
            if (otpBg) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(otpR, 8.0f, 8.0f), otpBg.Get());
            }
            if (m_centerSmallFormat && fgB) {
                std::wstring tag = L"复制 " + otp;
                dc->DrawTextW(tag.c_str(), static_cast<UINT32>(tag.size()), m_centerSmallFormat.Get(), otpR, fgB.Get());
            }
        }
    }
}

void IslandWindow::HandleClick(float dipX, float dipY) {
D2D1_RECT_F cap = CurrentCapsuleRectDip();
    if (!m_expanded) {
        if (m_mailAlertActive) {
            std::wstring otp = ExtractVerificationCode(m_mailAlertItem.subject);
            std::wstring url = m_mailAlertItem.webmailUrl;
            m_mailAlertActive = false;
            KillTimer(m_overlayHwnd, kTimerMailAlert);
            UpdateTargetSize();
            if (m_ctx) {
                m_ctx->RequestFrame();
            }
            if (!otp.empty()) {
                CopyWideToSystemClipboard(m_overlayHwnd, otp);
                ShowToast(L"已复制验证码: " + otp);
            } else if (!url.empty()) {
                ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            return;
        }
        SetExpanded(true);
        return;
    }

    // 顶部页签点击（6 个页签）
    for (int i = 0; i < 6; ++i) {
        D2D1_RECT_F tabR = D2D1::RectF(cap.left + 12.0f + i * 62.0f, cap.top + 12.0f,
                                       cap.left + 12.0f + i * 62.0f + 56.0f, cap.top + 38.0f);
        if (PtInRectF(tabR, dipX, dipY)) {
            KillTimer(m_overlayHwnd, kTimerTabDwell);
            m_dwellPendingTab = -1;
            if (m_activeTab != static_cast<Tab>(i)) {
                m_activeTab = static_cast<Tab>(i);
                m_tabContentAlpha.Snap(0.18f);
                m_tabContentAlpha.target = 1.0f;
            }
            m_tabPillX.target = static_cast<float>(i) * 62.0f;
            m_inputFocused = false;
            SyncSysPerfTimer();
            if (m_activeTab == Tab::Overview) {
                UpdateHydrationTargets(false);
            }
            m_dirty = true;
            if (m_ctx) {
                m_ctx->RequestFrame();
            }
            return;
        }
    }

    // 底部快捷微按钮：控制中心 / 设置
    D2D1_RECT_F ccQuick = D2D1::RectF(cap.right - 134.0f, cap.bottom - 24.0f, cap.right - 72.0f, cap.bottom - 6.0f);
    D2D1_RECT_F setQuick = D2D1::RectF(cap.right - 66.0f, cap.bottom - 24.0f, cap.right - 16.0f, cap.bottom - 6.0f);
    if (PtInRectF(ccQuick, dipX, dipY) && m_ctx) {
        m_ctx->ToggleControlCenter();
        return;
    }
    if (PtInRectF(setQuick, dipX, dipY) && m_ctx) {
        m_ctx->ToggleSettings();
        return;
    }

    // 固定按钮点击
    D2D1_RECT_F pinR = D2D1::RectF(cap.right - 68.0f, cap.top + 12.0f, cap.right - 16.0f, cap.top + 38.0f);
    if (PtInRectF(pinR, dipX, dipY)) {
        m_pinned = !m_pinned;
        if (m_ctx) {
            m_ctx->ConfigMgr().Config().islandPinned = m_pinned;
            m_ctx->ConfigMgr().Save();
            m_ctx->RequestFrame();
        }
        return;
    }

    D2D1_RECT_F contentRect = D2D1::RectF(cap.left + 16.0f, cap.top + 50.0f, cap.right - 16.0f, cap.bottom - 32.0f);

    if (m_activeTab == Tab::Overview) {
        const float gap = 10.0f;
        const float halfW = (contentRect.right - contentRect.left - gap) * 0.5f;
        const float halfH = (contentRect.bottom - contentRect.top - gap) * 0.5f;
        D2D1_RECT_F cPerf = D2D1::RectF(contentRect.left, contentRect.top, contentRect.left + halfW, contentRect.top + halfH);
        D2D1_RECT_F cFocus = D2D1::RectF(cPerf.right + gap, contentRect.top, contentRect.right, contentRect.top + halfH);
        D2D1_RECT_F cHydr = D2D1::RectF(contentRect.left, cPerf.bottom + gap, contentRect.left + halfW, contentRect.bottom);
        D2D1_RECT_F cMedia = D2D1::RectF(cPerf.right + gap, cPerf.bottom + gap, contentRect.right, contentRect.bottom);

        D2D1_RECT_F fStart = D2D1::RectF(cFocus.left + 12.0f, cFocus.bottom - 32.0f, cFocus.left + 90.0f, cFocus.bottom - 8.0f);
        D2D1_RECT_F fReset = D2D1::RectF(cFocus.left + 96.0f, cFocus.bottom - 32.0f, cFocus.left + 154.0f, cFocus.bottom - 8.0f);
        D2D1_RECT_F fMode = D2D1::RectF(cFocus.left + 160.0f, cFocus.bottom - 32.0f, cFocus.right - 10.0f, cFocus.bottom - 8.0f);
        if (PtInRectF(fStart, dipX, dipY)) {
            m_focusRunning = !m_focusRunning;
            if (m_focusRunning) {
                if (m_focusRemainSec <= 0) m_focusRemainSec = m_focusBreakMode ? 5 * 60 : 25 * 60;
                SetTimer(m_overlayHwnd, kTimerFocusTick, 1000, nullptr);
            } else {
                KillTimer(m_overlayHwnd, kTimerFocusTick);
            }
            m_dirty = true;
            if (m_ctx) m_ctx->RequestFrame();
            return;
        }
        if (PtInRectF(fReset, dipX, dipY)) {
            m_focusRunning = false;
            KillTimer(m_overlayHwnd, kTimerFocusTick);
            m_focusRemainSec = m_focusBreakMode ? 5 * 60 : 25 * 60;
            m_dirty = true;
            if (m_ctx) m_ctx->RequestFrame();
            return;
        }
        if (PtInRectF(fMode, dipX, dipY)) {
            m_focusRunning = false;
            KillTimer(m_overlayHwnd, kTimerFocusTick);
            m_focusBreakMode = !m_focusBreakMode;
            m_focusRemainSec = m_focusBreakMode ? 5 * 60 : 25 * 60;
            m_dirty = true;
            if (m_ctx) m_ctx->RequestFrame();
            return;
        }

        D2D1_RECT_F sipQuick = D2D1::RectF(cHydr.right - 66.0f, cHydr.top + 30.0f, cHydr.right - 10.0f, cHydr.top + 62.0f);
        if (PtInRectF(sipQuick, dipX, dipY)) {
            m_hydration.AddSip();
            UpdateHydrationTargets(false);
            m_dirty = true;
            if (m_ctx) m_ctx->RequestFrame();
            return;
        }

        D2D1_RECT_F mPrev = D2D1::RectF(cMedia.left + 68.0f, cMedia.bottom - 34.0f, cMedia.left + 106.0f, cMedia.bottom - 10.0f);
        D2D1_RECT_F mPlay = D2D1::RectF(cMedia.left + 112.0f, cMedia.bottom - 34.0f, cMedia.left + 160.0f, cMedia.bottom - 10.0f);
        D2D1_RECT_F mNext = D2D1::RectF(cMedia.left + 166.0f, cMedia.bottom - 34.0f, cMedia.left + 204.0f, cMedia.bottom - 10.0f);
        if (PtInRectF(mPrev, dipX, dipY)) {
            m_ctx->Media().TrySkipPrevious();
        } else if (PtInRectF(mPlay, dipX, dipY)) {
            m_ctx->Media().TryTogglePlayPause();
        } else if (PtInRectF(mNext, dipX, dipY)) {
            m_ctx->Media().TrySkipNext();
        }
        return;
    } else if (m_activeTab == Tab::Music) {
        float btnY = contentRect.top + 96.0f;
        D2D1_RECT_F prevR = D2D1::RectF(contentRect.left + 132.0f, btnY, contentRect.left + 168.0f, btnY + 36.0f);
        D2D1_RECT_F playR = D2D1::RectF(contentRect.left + 186.0f, btnY, contentRect.left + 222.0f, btnY + 36.0f);
        D2D1_RECT_F nextR = D2D1::RectF(contentRect.left + 240.0f, btnY, contentRect.left + 276.0f, btnY + 36.0f);
        if (PtInRectF(prevR, dipX, dipY)) {
            m_ctx->Media().TrySkipPrevious();
        } else if (PtInRectF(playR, dipX, dipY)) {
            m_ctx->Media().TryTogglePlayPause();
        } else if (PtInRectF(nextR, dipX, dipY)) {
            m_ctx->Media().TrySkipNext();
        }
    } else if (m_activeTab == Tab::AiQuota) {
        D2D1_RECT_F refreshBtn = D2D1::RectF(contentRect.left, contentRect.top, contentRect.left + 68.0f, contentRect.top + 24.0f);
        D2D1_RECT_F manageBtn = D2D1::RectF(contentRect.left + 76.0f, contentRect.top, contentRect.left + 152.0f, contentRect.top + 24.0f);
        if (PtInRectF(refreshBtn, dipX, dipY)) {
            m_ctx->Quota().RefreshNow();
        } else if (PtInRectF(manageBtn, dipX, dipY)) {
            m_ctx->ToggleSettings();
        }
    } else if (m_activeTab == Tab::Mail) {
        D2D1_RECT_F refreshBtn = D2D1::RectF(contentRect.left, contentRect.top, contentRect.left + 68.0f, contentRect.top + 24.0f);
        D2D1_RECT_F bindBtn = D2D1::RectF(contentRect.left + 76.0f, contentRect.top, contentRect.left + 152.0f, contentRect.top + 24.0f);
        if (PtInRectF(refreshBtn, dipX, dipY)) {
            m_ctx->Mail().RefreshNow();
            return;
        }
        if (PtInRectF(bindBtn, dipX, dipY)) {
            m_ctx->ToggleSettings();
            return;
        }
        auto mails = m_ctx->Mail().UnreadHeaders();
        constexpr int kVis = 4;
        constexpr float kRowH = 38.0f;
        for (int row = 0; row < kVis; ++row) {
            size_t idx = static_cast<size_t>(m_mailScroll + row);
            if (idx >= mails.size()) {
                break;
            }
            float y = contentRect.top + 32.0f + row * (kRowH + 4.0f);
            D2D1_RECT_F r = D2D1::RectF(contentRect.left, y, contentRect.right, y + kRowH);
            if (PtInRectF(r, dipX, dipY)) {
                std::wstring otp = ExtractVerificationCode(mails[idx].subject);
                D2D1_RECT_F otpR = D2D1::RectF(r.right - 116.0f, r.top + 6.0f, r.right - 8.0f, r.bottom - 6.0f);
                if (!otp.empty() && PtInRectF(otpR, dipX, dipY)) {
                    CopyWideToSystemClipboard(m_overlayHwnd, otp);
                    ShowToast(L"已复制验证码: " + otp);
                    return;
                }
                if (!mails[idx].webmailUrl.empty()) {
                    ShellExecuteW(nullptr, L"open", mails[idx].webmailUrl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                }
                return;
            }
        }
    } else if (m_activeTab == Tab::Clipboard) {
        D2D1_RECT_F pauseR = D2D1::RectF(contentRect.left, contentRect.top, contentRect.left + 74.0f, contentRect.top + 24.0f);
        D2D1_RECT_F clearR = D2D1::RectF(contentRect.left + 82.0f, contentRect.top, contentRect.left + 134.0f, contentRect.top + 24.0f);
        if (PtInRectF(pauseR, dipX, dipY)) {
            m_clipboard.SetPaused(!m_clipboard.IsPaused());
            m_clipboard.Save();
            m_ctx->RequestFrame();
            return;
        }
        if (PtInRectF(clearR, dipX, dipY)) {
            m_clipboard.ClearAll();
            m_clipScroll = 0;
            ShowToast(L"已清空记录");
            return;
        }

        constexpr int kVisibleRows = 4;
        constexpr float kRowH = 32.0f;
        const auto& items = m_clipboard.Items();
        for (int row = 0; row < kVisibleRows; ++row) {
            size_t idx = static_cast<size_t>(m_clipScroll + row);
            if (idx >= items.size()) {
                break;
            }
            float y = contentRect.top + 32.0f + row * (kRowH + 4.0f);
            D2D1_RECT_F rowR = D2D1::RectF(contentRect.left, y, contentRect.right, y + kRowH);
            D2D1_RECT_F delR = D2D1::RectF(rowR.right - 26.0f, y + 4.0f, rowR.right - 4.0f, y + kRowH - 4.0f);
            if (PtInRectF(delR, dipX, dipY)) {
                m_clipboard.DeleteItem(idx);
                m_ctx->RequestFrame();
                return;
            }
            if (PtInRectF(rowR, dipX, dipY)) {
                if (m_clipboard.CopyItemToSystem(idx)) {
                    ShowToast(L"已复制到剪贴板");
                }
                return;
            }
        }
    } else if (m_activeTab == Tab::Notes) {
        D2D1_RECT_F inputR = D2D1::RectF(contentRect.left, contentRect.top, contentRect.right - 40.0f, contentRect.top + 30.0f);
        D2D1_RECT_F addR = D2D1::RectF(contentRect.right - 34.0f, contentRect.top, contentRect.right, contentRect.top + 30.0f);

        if (PtInRectF(inputR, dipX, dipY)) {
            // 仅在点击随手记输入框时按需激活焦点以支持键盘与中文 IME 输入
            m_inputFocused = true;
            SetForegroundWindow(m_overlayHwnd);
            SetFocus(m_overlayHwnd);
            m_ctx->RequestFrame();
            return;
        }
        if (PtInRectF(addR, dipX, dipY)) {
            if (m_notes.AddNote(m_noteInput)) {
                m_noteInput.clear();
                m_noteScroll = 0;
            }
            m_ctx->RequestFrame();
            return;
        }

        m_inputFocused = false;
        constexpr int kVisibleRows = 4;
        constexpr float kRowH = 30.0f;
        const auto& items = m_notes.Items();
        for (int row = 0; row < kVisibleRows; ++row) {
            size_t idx = static_cast<size_t>(m_noteScroll + row);
            if (idx >= items.size()) {
                break;
            }
            float y = contentRect.top + 38.0f + row * (kRowH + 4.0f);
            D2D1_RECT_F rowR = D2D1::RectF(contentRect.left, y, contentRect.right, y + kRowH);
            D2D1_RECT_F delR = D2D1::RectF(rowR.right - 26.0f, y + 3.0f, rowR.right - 4.0f, y + kRowH - 3.0f);
            if (PtInRectF(delR, dipX, dipY)) {
                m_notes.DeleteNote(idx);
                m_ctx->RequestFrame();
                return;
            }
            if (PtInRectF(rowR, dipX, dipY)) {
                m_notes.ToggleDone(idx);
                m_ctx->RequestFrame();
                return;
            }
        }
    }
}

void IslandWindow::SetFullscreenHidden(bool hidden) {
    m_fullscreenHidden = hidden;
    if (!m_overlayHwnd) {
        return;
    }
    if (hidden) {
        RegisterMouseRawInput(false);
        KillTimer(m_overlayHwnd, kTimerAutoCollapse);
        KillTimer(m_overlayHwnd, kTimerHoverExpand);
        KillTimer(m_overlayHwnd, kTimerMinuteClock);
        KillTimer(m_overlayHwnd, kTimerPetBlink);
        KillTimer(m_overlayHwnd, kTimerNextLyric);
        KillTimer(m_overlayHwnd, kTimerPlaybackTick);
        m_hoverExpandArmed = false;
        m_inputFocused = false;
        if (!m_pinned) {
            m_expanded = false;
            UpdateTargetSize();
        }
        ShowWindow(m_overlayHwnd, SW_HIDE);
    } else {
        RefreshPowerStatus();
        RefreshCompactClockText();
        ScheduleMinuteClockTimer();
        if (m_petEnabled) {
            RegisterMouseRawInput(true);
            ScheduleNextPetBlink();
        }
        SyncLyricsAndPlaybackTimers();
        ShowWindow(m_overlayHwnd, SW_SHOWNOACTIVATE);
        EnsureTopmostOverDesktop();
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
    }
}

void IslandWindow::EnsureTopmostOverDesktop() {
    if (m_fullscreenHidden || !m_overlayHwnd) {
        return;
    }
    m_allowElevate = true;
    SetWindowPos(m_overlayHwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    m_allowElevate = false;
}

void IslandWindow::RefreshTheme(bool isLightTheme) {
    m_isLightTheme = isLightTheme;
    ApplyBackdropAcrylic(m_isLightTheme);
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

void IslandWindow::RefreshDisplayGeometry() {
    if (!m_overlayHwnd) {
        return;
    }
    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hMon, &mi)) {
        m_workArea = mi.rcWork;
    }
    m_dpiScale = static_cast<float>(GetDpiForWindow(m_overlayHwnd)) / 96.0f;
    m_overlayW = static_cast<int>(std::ceil(kMaxOverlayW * m_dpiScale));
    m_overlayH = static_cast<int>(std::ceil(kMaxOverlayH * m_dpiScale));
    int workW = m_workArea.right - m_workArea.left;
    m_overlayX = m_workArea.left + (workW - m_overlayW) / 2;
    m_overlayY = m_workArea.top + static_cast<int>(std::lround(kTopMarginDip * m_dpiScale));
    m_lastBackdropW = 0;
    m_lastBackdropH = 0;
    m_lastBackdropR = 0;

    if (m_swapChain && m_d2dContext) {
        m_d2dContext->SetTarget(nullptr);
        m_targetBitmap.Reset();
        m_swapChain->ResizeBuffers(2, static_cast<UINT>(m_overlayW), static_cast<UINT>(m_overlayH), DXGI_FORMAT_B8G8R8A8_UNORM, 0);
        BindBackBuffer();
    }
    SyncWindowBounds();
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

void IslandWindow::OnDeviceLost() {
    ReleaseRenderResources();
}

void IslandWindow::OnDeviceRestored() {
    if (CreateRenderResources() && m_ctx) {
        m_ctx->RequestFrame();
    }
}

LRESULT CALLBACK IslandWindow::BackdropWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    return GlassBackdrop::HandleBackdropMessage(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK IslandWindow::OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    IslandWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<IslandWindow*>(cs->lpCreateParams);
        if (self) {
            self->m_overlayHwnd = hwnd;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<IslandWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self) {
        return self->HandleOverlayMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT IslandWindow::HandleOverlayMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_TIMER || msg == WM_LBUTTONUP || msg == WM_LBUTTONDOWN ||
        msg == WM_CHAR || msg == WM_KEYDOWN || msg == WM_MOUSEWHEEL ||
        msg == WM_MOUSELEAVE || msg == WM_CLIPBOARDUPDATE) {
        m_dirty = true;
    }
    switch (msg) {
    case WM_MOUSEACTIVATE: {
        // 默认绝不抢占前台窗口焦点；仅在点击随手记输入框时允许激活输入
        POINT pt{};
        GetCursorPos(&pt);
        ScreenToClient(m_overlayHwnd, &pt);
        float dipX = static_cast<float>(pt.x) / m_dpiScale;
        float dipY = static_cast<float>(pt.y) / m_dpiScale;
        if (IsPointInNotesInput(dipX, dipY)) {
            return MA_ACTIVATE;
        }
        return MA_NOACTIVATE;
    }

    case WM_WINDOWPOSCHANGING: {
        auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
        if (wp && !m_allowElevate) {
            wp->flags |= SWP_NOZORDER;
        }
        return 0;
    }

    case WM_NCHITTEST: {
        POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ScreenToClient(m_overlayHwnd, &pt);
        float dipX = static_cast<float>(pt.x) / m_dpiScale;
        float dipY = static_cast<float>(pt.y) / m_dpiScale;
        return IsPointInCurrentCapsule(dipX, dipY) ? HTCLIENT : HTTRANSPARENT;
    }

    case WM_LBUTTONDOWN: {
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        if (m_expanded && m_activeTab == Tab::Music && m_ctx && m_ctx->Media().State().hasTimeline) {
            if (PtInRectF(MusicSeekBarRect(), dipX, dipY)) {
                m_draggingSeek = true;
                SetCapture(m_overlayHwnd);
                HandleMusicSeekDrag(dipX);
                return 0;
            }
        }
        return 0;
    }

    case WM_MOUSEMOVE: {
        if (!m_trackingMouse) {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = m_overlayHwnd;
            TrackMouseEvent(&tme);
            m_trackingMouse = true;
            UpdateTargetSize();
            m_dirty = true;
        }
        KillTimer(m_overlayHwnd, kTimerAutoCollapse);
        m_mouseDipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        m_mouseDipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;

        if (m_draggingSeek) {
            HandleMusicSeekDrag(m_mouseDipX);
            return 0;
        }

        // 鼠标移入收起态立即给予微弹性呼吸脉冲，经 75ms 丝滑展开（无需点击，且不抢焦点）
        if (!m_expanded) {
            if (!m_hoverExpandArmed) {
                m_hoverExpandArmed = true;
                m_width.velocity += 220.0f;
                m_height.velocity += 45.0f;
                m_dirty = true;
                if (m_ctx) {
                    m_ctx->RequestFrame();
                }
                SetTimer(m_overlayHwnd, kTimerHoverExpand, 75, nullptr);
            }
        } else if (m_ctx) {
            // 展开态页签轨道光标跟随 + 停驻 140ms 自动切换
            D2D1_RECT_F cap = CurrentCapsuleRectDip();
            const float railL = cap.left + 10.0f;
            const float railR = railL + 6.0f * 62.0f - 2.0f;
            if (m_mouseDipX >= railL && m_mouseDipX <= railR &&
                m_mouseDipY >= cap.top + 8.0f && m_mouseDipY <= cap.top + 42.0f) {
                int tabIdx = std::clamp(static_cast<int>((m_mouseDipX - (cap.left + 12.0f)) / 62.0f), 0, 5);
                m_tabPillX.target = static_cast<float>(tabIdx) * 62.0f;
                if (tabIdx != m_hoveredTab) {
                    m_hoveredTab = tabIdx;
                    if (tabIdx != static_cast<int>(m_activeTab)) {
                        m_dwellPendingTab = tabIdx;
                        SetTimer(m_overlayHwnd, kTimerTabDwell, 140, nullptr);
                    } else {
                        m_dwellPendingTab = -1;
                        KillTimer(m_overlayHwnd, kTimerTabDwell);
                    }
                }
            } else if (m_hoveredTab != -1) {
                m_hoveredTab = -1;
                m_dwellPendingTab = -1;
                KillTimer(m_overlayHwnd, kTimerTabDwell);
                m_tabPillX.target = static_cast<float>(static_cast<int>(m_activeTab)) * 62.0f;
            }
            m_dirty = true;
            m_ctx->RequestFrame();
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        m_trackingMouse = false;
        m_hoverExpandArmed = false;
        m_hoveredTab = -1;
        m_dwellPendingTab = -1;
        KillTimer(m_overlayHwnd, kTimerHoverExpand);
        KillTimer(m_overlayHwnd, kTimerTabDwell);
        m_tabPillX.target = static_cast<float>(static_cast<int>(m_activeTab)) * 62.0f;
        m_mouseDipX = -1.0f;
        m_mouseDipY = -1.0f;
        if (m_expanded && !m_pinned && !m_inputFocused) {
            SetTimer(m_overlayHwnd, kTimerAutoCollapse, 400, nullptr);
        } else if (!m_expanded) {
            UpdateTargetSize();
            m_dirty = true;
        }
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
        return 0;

    case WM_INPUT:
        UpdatePetGazeFromGlobalCursor();
        return 0;

    case WM_LBUTTONUP: {
        if (m_draggingSeek) {
            m_draggingSeek = false;
            ReleaseCapture();
            return 0;
        }
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        HandleClick(dipX, dipY);
        return 0;
    }

    case WM_MOUSEWHEEL: {
        if (m_expanded) {
            int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            int step = (delta > 0) ? -1 : 1;
            if (m_activeTab == Tab::Clipboard) {
                m_clipScroll = std::max(0, m_clipScroll + step);
                if (m_ctx) {
                    m_ctx->RequestFrame();
                }
            } else if (m_activeTab == Tab::Notes) {
                m_noteScroll = std::max(0, m_noteScroll + step);
                if (m_ctx) {
                    m_ctx->RequestFrame();
                }
            } else if (m_activeTab == Tab::AiQuota) {
                m_aiScroll = std::max(0, m_aiScroll + step);
                if (m_ctx) {
                    m_ctx->RequestFrame();
                }
            } else if (m_activeTab == Tab::Mail) {
                m_mailScroll = std::max(0, m_mailScroll + step);
                if (m_ctx) {
                    m_ctx->RequestFrame();
                }
            }
        }
        return 0;
    }

    case WM_CHAR: {
        if (m_inputFocused && m_expanded && m_activeTab == Tab::Notes) {
            wchar_t ch = static_cast<wchar_t>(wParam);
            if (ch == L'\r') {
                if (m_notes.AddNote(m_noteInput)) {
                    m_noteInput.clear();
                    m_noteScroll = 0;
                }
            } else if (ch == L'\b') {
                if (!m_noteInput.empty()) {
                    m_noteInput.pop_back();
                }
            } else if (ch >= 0x20 && m_noteInput.size() < 80) {
                m_noteInput.push_back(ch);
            }
            if (m_ctx) {
                m_ctx->RequestFrame();
            }
            return 0;
        }
        break;
    }

    case WM_KEYDOWN: {
        if (m_inputFocused && wParam == VK_ESCAPE) {
            m_inputFocused = false;
            if (m_ctx) {
                m_ctx->RequestFrame();
            }
            return 0;
        }
        break;
    }

    case WM_KILLFOCUS:
        if (m_inputFocused) {
            m_inputFocused = false;
            if (m_expanded && !m_pinned && !m_trackingMouse) {
                SetTimer(m_overlayHwnd, kTimerAutoCollapse, 420, nullptr);
            }
            if (m_ctx) {
                m_ctx->RequestFrame();
            }
        }
        return 0;

    case WM_CLIPBOARDUPDATE:
        if (m_clipboard.OnClipboardUpdate() && m_expanded && m_activeTab == Tab::Clipboard && m_ctx) {
            m_ctx->RequestFrame();
        }
        return 0;

    case WM_POWERBROADCAST:
        if (wParam == PBT_APMPOWERSTATUSCHANGE) {
            RefreshPowerStatus();
            UpdateTargetSize();
            if (m_ctx) {
                m_ctx->RequestFrame();
            }
        }
        return TRUE;

    case WM_TIMER:
        if (wParam == kTimerHoverExpand) {
            KillTimer(m_overlayHwnd, kTimerHoverExpand);
            m_hoverExpandArmed = false;
            if (m_trackingMouse && !m_expanded) {
                SetExpanded(true);
            }
        } else if (wParam == kTimerAutoCollapse) {
            KillTimer(m_overlayHwnd, kTimerAutoCollapse);
            if (!m_trackingMouse && !m_pinned && !m_inputFocused) {
                SetExpanded(false);
            }
        } else if (wParam == kTimerPetBlink) {
            KillTimer(m_overlayHwnd, kTimerPetBlink);
            if (m_petEnabled && !m_fullscreenHidden) {
                m_petBlinking = true;
                m_petBlinkPhase = 0.0f;
                ScheduleNextPetBlink();
                if (m_ctx) {
                    m_ctx->RequestFrame();
                }
            }
        } else if (wParam == kTimerNextLyric) {
            KillTimer(m_overlayHwnd, kTimerNextLyric);
            SyncLyricsAndPlaybackTimers();
            if (m_ctx) {
                m_ctx->RequestFrame();
            }
        } else if (wParam == kTimerPlaybackTick) {
            if (m_ctx && m_ctx->Media().State().isPlaying && !m_fullscreenHidden) {
                m_ctx->RequestFrame();
            } else {
                KillTimer(m_overlayHwnd, kTimerPlaybackTick);
            }
        } else if (wParam == kTimerMailAlert) {
            KillTimer(m_overlayHwnd, kTimerMailAlert);
            m_mailAlertActive = false;
            UpdateTargetSize();
            if (m_ctx) {
                m_ctx->RequestFrame();
            }
        } else if (wParam == kTimerMinuteClock) {
            KillTimer(m_overlayHwnd, kTimerMinuteClock);
            RefreshCompactClockText();
            ScheduleMinuteClockTimer();
            if (!m_expanded && m_ctx) {
                m_ctx->RequestFrame();
            }
        } else if (wParam == kTimerTabDwell) {
            KillTimer(m_overlayHwnd, kTimerTabDwell);
            if (m_expanded && m_dwellPendingTab >= 0 && m_dwellPendingTab < 6 &&
                m_dwellPendingTab != static_cast<int>(m_activeTab)) {
                m_activeTab = static_cast<Tab>(m_dwellPendingTab);
                m_tabPillX.target = static_cast<float>(m_dwellPendingTab) * 62.0f;
                m_tabContentAlpha.Snap(0.18f);
                m_tabContentAlpha.target = 1.0f;
                m_inputFocused = false;
                SyncSysPerfTimer();
                if (m_activeTab == Tab::Overview) {
                    UpdateHydrationTargets(false);
                }
                m_dirty = true;
                if (m_ctx) {
                    m_ctx->RequestFrame();
                }
            }
            m_dwellPendingTab = -1;
        } else if (wParam == kTimerSysPerf) {
            if (m_expanded && m_activeTab == Tab::Overview && !m_fullscreenHidden) {
                SampleSystemPerformance();
                m_dirty = true;
                if (m_ctx) {
                    m_ctx->RequestFrame();
                }
            } else {
                KillTimer(m_overlayHwnd, kTimerSysPerf);
            }
        } else if (wParam == kTimerFocusTick) {
            if (m_focusRunning) {
                if (m_focusRemainSec > 0) {
                    --m_focusRemainSec;
                }
                if (m_focusRemainSec <= 0) {
                    m_focusRunning = false;
                    KillTimer(m_overlayHwnd, kTimerFocusTick);
                    ShowToast(m_focusBreakMode ? L"休息结束，回到专注" : L"番茄专注完成！");
                    m_focusBreakMode = !m_focusBreakMode;
                    m_focusRemainSec = m_focusBreakMode ? 5 * 60 : 25 * 60;
                }
                m_dirty = true;
                if (m_ctx) {
                    m_ctx->RequestFrame();
                }
            } else {
                KillTimer(m_overlayHwnd, kTimerFocusTick);
            }
        } else if (wParam == kTimerToastClear) {
            KillTimer(m_overlayHwnd, kTimerToastClear);
            m_toastText.clear();
            if (m_ctx) {
                m_ctx->RequestFrame();
            }
        }
        return 0;

    case WM_DPICHANGED:
        RefreshDisplayGeometry();
        return 0;

    default:
        break;
    }

    return DefWindowProcW(m_overlayHwnd, msg, wParam, lParam);
}

} // namespace lg
