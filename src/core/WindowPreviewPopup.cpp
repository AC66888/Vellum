#include "core/WindowPreviewPopup.h"
#include "core/AppContext.h"
#include "core/ClickAuditLog.h"
#include "core/WorkerPool.h"
#include "core/GraphicsDevice.h"
#include "core/IconCache.h"

#include <windowsx.h>
#include <shellapi.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>

namespace lg {

namespace {

constexpr wchar_t kGlobalPreviewRenderClass[] = L"LiquidGlassGlobalPreviewRender";
constexpr wchar_t kGlobalPreviewHitClass[] = L"LiquidGlassGlobalPreviewHit";

bool PtInRectF(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

} // namespace

WindowPreviewPopup::~WindowPreviewPopup() {
    Shutdown();
}

void WindowPreviewPopup::Initialize(AppContext& ctx) {
    m_ctx = &ctx;
    m_ctx->RegisterTransientPopupCloser(this, [this]() {
        HideImmediate();
    });
}

void WindowPreviewPopup::Shutdown() {
    if (m_ctx) {
        m_ctx->UnregisterTransientPopupCloser(this);
    }
    HideImmediate();
    if (m_peekHwnd) {
        DestroyWindow(m_peekHwnd);
        m_peekHwnd = nullptr;
    }
    ReleaseRenderResources();
    if (m_hitHwnd) {
        DestroyWindow(m_hitHwnd);
        m_hitHwnd = nullptr;
    }
    if (m_renderHwnd) {
        DestroyWindow(m_renderHwnd);
        m_renderHwnd = nullptr;
    }
    m_ctx = nullptr;
}

void WindowPreviewPopup::OnDeviceLost() {
    HideImmediate();
    ReleaseRenderResources();
}

void WindowPreviewPopup::OnDeviceRestored() {
    // 按需在下次弹出时懒重建即可
}

void WindowPreviewPopup::OnDisplayChanged() {
    if (!m_ctx) return;
    if (m_renderHwnd) m_ctx->ApplyCaptureAffinity(m_renderHwnd);
    if (m_hitHwnd) m_ctx->ApplyCaptureAffinity(m_hitHwnd);
    if (m_peekHwnd) m_ctx->ApplyCaptureAffinity(m_peekHwnd);
}

void WindowPreviewPopup::ReleaseRenderResources() {
    HideLivePeek();
    if (m_peekD2d) {
        m_peekD2d->SetTarget(nullptr);
    }
    m_peekTargetBmp.Reset();
    m_peekDcompVisual.Reset();
    m_peekDcompTarget.Reset();
    m_peekSwapChain.Reset();
    m_peekD2d.Reset();
    UnregisterThumbnails();
    m_appIcon.Reset();
    m_titleFmt.Reset();
    if (m_d2d) {
        m_d2d->SetTarget(nullptr);
    }
    m_targetBmp.Reset();
    m_dcompVisual.Reset();
    m_dcompTarget.Reset();
    m_swapChain.Reset();
    m_d2d.Reset();
    m_bufW = 0;
    m_bufH = 0;
}

bool WindowPreviewPopup::IsVisible() const {
    return m_visible && m_renderHwnd && IsWindowVisible(m_renderHwnd);
}

void WindowPreviewPopup::UnregisterThumbnails() {
    for (auto& c : m_cards) {
        if (c.thumb) {
            DwmUnregisterThumbnail(c.thumb);
            c.thumb = nullptr;
        }
    }
    m_cards.clear();
}

void WindowPreviewPopup::RequestShow(PreviewRequest req) {
    if (!m_ctx || req.windows.empty()) {
        return;
    }

    // 已经正在显示同一个图标的预览：取消隐藏定时器即可，零开销
    if (m_visible && m_activeReq.owner == req.owner && m_activeReq.itemKey == req.itemKey) {
        if (m_hitHwnd) {
            KillTimer(m_hitHwnd, kTimerDelayedHide);
        }
        m_hasPendingReq = false;
        return;
    }

    // 确保定时宿主窗口存在（首次懒创建单例）
    if (!m_hitHwnd) {
        if (!EnsureWindowsAndResources(
                std::max(1, static_cast<int>(std::lround(760.0f * req.dpiScale))),
                std::max(1, static_cast<int>(std::lround(176.0f * req.dpiScale))),
                req.dpiScale)) {
            return;
        }
    }

    m_pendingReq = std::move(req);
    m_hasPendingReq = true;
    KillTimer(m_hitHwnd, kTimerDelayedHide);
    // 隐藏态 120ms 防抖；已显示横向切换应用 60ms 防抖，杜绝 1 秒抽搐 13 次
    const UINT delayMs = m_visible ? kSwitchDebounceMs : kShowDebounceMs;
    SetTimer(m_hitHwnd, kTimerDebounceShow, delayMs, nullptr);
}

void WindowPreviewPopup::CancelPendingShow(void* owner) {
    if (m_hasPendingReq && (owner == nullptr || m_pendingReq.owner == owner)) {
        m_hasPendingReq = false;
        if (m_hitHwnd) {
            KillTimer(m_hitHwnd, kTimerDebounceShow);
        }
    }
}

void WindowPreviewPopup::RequestHideDelayed(void* owner, UINT delayMs) {
    CancelPendingShow(owner);
    if (!m_visible || !m_hitHwnd) {
        return;
    }
    if (owner != nullptr && m_activeReq.owner != owner) {
        return;
    }
    SetTimer(m_hitHwnd, kTimerDelayedHide, delayMs, nullptr);
}

void WindowPreviewPopup::HideImmediate() {
    HideLivePeek();
    m_hasPendingReq = false;
    if (m_hitHwnd) {
        KillTimer(m_hitHwnd, kTimerDebounceShow);
        KillTimer(m_hitHwnd, kTimerDelayedHide);
        KillTimer(m_hitHwnd, kTimerSafetyGuard);
        KillTimer(m_hitHwnd, kTimerPeekShow);
    }
    UnregisterThumbnails();
    m_visible = false;
    m_trackingLeave = false;
    m_hoverCard = -1;
    m_hoverClose = -1;
    m_openedFgHwnd = nullptr;
    m_leaveStartMs = 0;
    if (m_hitHwnd && IsWindowVisible(m_hitHwnd)) {
        ShowWindow(m_hitHwnd, SW_HIDE);
    }
    if (m_renderHwnd && IsWindowVisible(m_renderHwnd)) {
        ShowWindow(m_renderHwnd, SW_HIDE);
    }
}

bool WindowPreviewPopup::EnsureWindowsAndResources(int needW, int needH, float dpiScale) {
    if (!m_ctx) return false;
    auto& g = m_ctx->Graphics();
    HINSTANCE hInst = m_ctx->Instance();
    m_dpiScale = std::max(1.0f, dpiScale);

    if (!m_renderHwnd) {
        WNDCLASSEXW rwc{};
        rwc.cbSize = sizeof(rwc);
        rwc.lpfnWndProc = &WindowPreviewPopup::RenderWndProc;
        rwc.hInstance = hInst;
        rwc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        rwc.lpszClassName = kGlobalPreviewRenderClass;
        RegisterClassExW(&rwc);

        m_renderHwnd = CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
            kGlobalPreviewRenderClass, L"", WS_POPUP,
            0, 0, needW, needH,
            nullptr, nullptr, hInst, this);
        if (!m_renderHwnd) return false;

        WNDCLASSEXW hwc{};
        hwc.cbSize = sizeof(hwc);
        hwc.lpfnWndProc = &WindowPreviewPopup::HitWndProc;
        hwc.hInstance = hInst;
        hwc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        hwc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        hwc.lpszClassName = kGlobalPreviewHitClass;
        RegisterClassExW(&hwc);

        m_hitHwnd = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
            kGlobalPreviewHitClass, L"", WS_POPUP,
            0, 0, needW, needH,
            nullptr, nullptr, hInst, this);
        if (!m_hitHwnd) return false;
        SetLayeredWindowAttributes(m_hitHwnd, 0, 1, LWA_ALPHA);

        ClickAuditLog::Instance().Log("PREVIEW", "Created singleton GlobalPreview render=0x%p hit=0x%p",
                                      static_cast<void*>(m_renderHwnd), static_cast<void*>(m_hitHwnd));
    }

    // 预分配并只扩容不缩容：彻底消除单窗/多窗切换时的 SwapChain 频繁 ResizeBuffers
    const int minW = std::max(needW, static_cast<int>(std::lround(760.0f * m_dpiScale)));
    const int minH = std::max(needH, static_cast<int>(std::lround(180.0f * m_dpiScale)));
    const bool needCreate = (!m_swapChain || !m_d2d || !m_dcompTarget);
    const bool needGrow = (!needCreate && (needW > m_bufW || needH > m_bufH));

    if (needCreate) {
        ReleaseRenderResources();
        m_bufW = minW;
        m_bufH = minH;

        Microsoft::WRL::ComPtr<IDXGISurface> surf;
        if (!g.CreateD2DDeviceContext(m_d2d) ||
            !g.CreateSwapChainForComposition(static_cast<UINT>(m_bufW), static_cast<UINT>(m_bufH), m_swapChain) ||
            FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&surf)))) {
            ReleaseRenderResources();
            return false;
        }
        const float dpi = 96.0f * m_dpiScale;
        D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            dpi, dpi);
        if (FAILED(m_d2d->CreateBitmapFromDxgiSurface(surf.Get(), &props, &m_targetBmp))) {
            ReleaseRenderResources();
            return false;
        }
        m_d2d->SetDpi(dpi, dpi);
        m_d2d->SetTarget(m_targetBmp.Get());

        IDCompositionDesktopDevice* dcomp = g.DCompDevice();
        if (!dcomp ||
            FAILED(dcomp->CreateTargetForHwnd(m_renderHwnd, FALSE, &m_dcompTarget)) ||
            FAILED(dcomp->CreateVisual(&m_dcompVisual)) ||
            FAILED(m_dcompVisual->SetContent(m_swapChain.Get())) ||
            FAILED(m_dcompTarget->SetRoot(m_dcompVisual.Get())) ||
            FAILED(dcomp->Commit())) {
            ReleaseRenderResources();
            return false;
        }
    } else if (needGrow) {
        m_bufW = std::max(m_bufW, needW);
        m_bufH = std::max(m_bufH, needH);
        m_d2d->SetTarget(nullptr);
        m_targetBmp.Reset();
        Microsoft::WRL::ComPtr<IDXGISurface> surf;
        if (FAILED(m_swapChain->ResizeBuffers(0, static_cast<UINT>(m_bufW), static_cast<UINT>(m_bufH), DXGI_FORMAT_UNKNOWN, 0)) ||
            FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&surf)))) {
            ReleaseRenderResources();
            return false;
        }
        const float dpi = 96.0f * m_dpiScale;
        D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            dpi, dpi);
        if (FAILED(m_d2d->CreateBitmapFromDxgiSurface(surf.Get(), &props, &m_targetBmp))) {
            ReleaseRenderResources();
            return false;
        }
        m_d2d->SetDpi(dpi, dpi);
        m_d2d->SetTarget(m_targetBmp.Get());
    }

    if (!m_titleFmt && g.DWriteFactory()) {
        g.DWriteFactory()->CreateTextFormat(
            L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 11.5f, L"zh-CN", &m_titleFmt);
        if (m_titleFmt) {
            m_titleFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            m_titleFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            m_titleFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            Microsoft::WRL::ComPtr<IDWriteInlineObject> sign;
            if (SUCCEEDED(g.DWriteFactory()->CreateEllipsisTrimmingSign(m_titleFmt.Get(), &sign))) {
                DWRITE_TRIMMING tr{};
                tr.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
                m_titleFmt->SetTrimming(&tr, sign.Get());
            }
        }
    }
    return true;
}

void WindowPreviewPopup::CommitShow(const PreviewRequest& req) {
    if (!m_ctx) return;

    std::vector<HWND> validWins;
    validWins.reserve(req.windows.size());
    for (HWND h : req.windows) {
        if (h && IsWindow(h)) validWins.push_back(h);
    }
    if (validWins.empty()) {
        HideImmediate();
        return;
    }

    m_activeReq = req;
    m_activeReq.windows = validWins;
    m_dpiScale = std::max(1.0f, req.dpiScale);

    const int count = static_cast<int>(validWins.size());
    constexpr float kPad = 12.0f;
    constexpr float kGap = 10.0f;
    float cardW = 190.0f;
    float cardH = 132.0f;
    const float monW = static_cast<float>(std::max<LONG>(400, req.monitorRect.right - req.monitorRect.left)) / m_dpiScale;
    const float maxTotalW = std::max(240.0f, monW - 48.0f);
    float totalW = kPad * 2.0f + static_cast<float>(count) * cardW + static_cast<float>(std::max(0, count - 1)) * kGap;
    if (totalW > maxTotalW) {
        const float shrink = (maxTotalW - kPad * 2.0f - static_cast<float>(std::max(0, count - 1)) * kGap)
                           / std::max(1.0f, static_cast<float>(count) * cardW);
        cardW = std::max(120.0f, cardW * shrink);
        cardH = std::max(96.0f, cardH * std::max(0.75f, shrink));
        totalW = kPad * 2.0f + static_cast<float>(count) * cardW + static_cast<float>(std::max(0, count - 1)) * kGap;
    }
    const float totalH = kPad * 2.0f + cardH;

    m_visW = std::max(1, static_cast<int>(std::lround(totalW * m_dpiScale)));
    m_visH = std::max(1, static_cast<int>(std::lround(totalH * m_dpiScale)));

    if (!EnsureWindowsAndResources(m_visW, m_visH, m_dpiScale)) {
        return;
    }

    // 计算位置（防出屏，锚定在最靠上可见边缘再往上留 10px）
    int px = req.anchorCenterX - m_visW / 2;
    int py = req.anchorTopY - static_cast<int>(std::lround(10.0f * m_dpiScale)) - m_visH;
    const int monL = req.monitorRect.left + static_cast<int>(std::lround(12.0f * m_dpiScale));
    const int monR = req.monitorRect.right - static_cast<int>(std::lround(12.0f * m_dpiScale));
    if (monR > monL + m_visW) {
        px = std::clamp(px, monL, monR - m_visW);
    }
    py = std::max<int>(req.monitorRect.top + 8, py);

    // 刷新图标与卡片缩略图（传空 iconPath 以优先走 IShellItemImageFactory 支持 UWP/高分图标，且按 32px 独立键不污染 64px 缓存）
    UnregisterThumbnails();
    m_appIcon.Reset();
    if (!req.appPath.empty() && m_d2d) {
        m_d2d->SetTarget(nullptr);
        m_appIcon = m_ctx->Icons().GetIconBitmap(
            m_d2d.Get(), m_ctx->Graphics().WICFactory(),
            req.appPath, L"", 0, 32);
        m_d2d->SetTarget(m_targetBmp.Get());
    }
    if (m_ctx) {
        if (m_renderHwnd) m_ctx->ApplyCaptureAffinity(m_renderHwnd);
        if (m_hitHwnd) m_ctx->ApplyCaptureAffinity(m_hitHwnd);
    }

    m_cards.reserve(validWins.size());
    float curX = kPad;
    for (HWND targetHwnd : validWins) {
        CardLayout card{};
        card.targetHwnd = targetHwnd;
        wchar_t titleBuf[256]{};
        if (GetWindowTextW(targetHwnd, titleBuf, ARRAYSIZE(titleBuf)) > 0) {
            card.title = titleBuf;
        } else {
            card.title = req.fallbackTitle;
        }
        card.cardRect = D2D1::RectF(curX, kPad, curX + cardW, kPad + cardH);
        card.closeRect = D2D1::RectF(card.cardRect.right - 22.0f, card.cardRect.top + 4.0f,
                                     card.cardRect.right - 4.0f, card.cardRect.top + 22.0f);
        card.thumbRect = D2D1::RectF(card.cardRect.left + 8.0f, card.cardRect.top + 28.0f,
                                     card.cardRect.right - 8.0f, card.cardRect.bottom - 8.0f);

        HTHUMBNAIL hThumb = nullptr;
        if (SUCCEEDED(DwmRegisterThumbnail(m_renderHwnd, targetHwnd, &hThumb)) && hThumb) {
            card.thumb = hThumb;
            SIZE srcSz{};
            if (FAILED(DwmQueryThumbnailSourceSize(hThumb, &srcSz)) || srcSz.cx <= 0 || srcSz.cy <= 0) {
                srcSz.cx = 16;
                srcSz.cy = 9;
            }
            const float availW = (card.thumbRect.right - card.thumbRect.left) * m_dpiScale;
            const float availH = (card.thumbRect.bottom - card.thumbRect.top) * m_dpiScale;
            const float aspect = static_cast<float>(srcSz.cx) / static_cast<float>(srcSz.cy);
            float fitW = availW;
            float fitH = fitW / aspect;
            if (fitH > availH) {
                fitH = availH;
                fitW = fitH * aspect;
            }
            const LONG dstL = static_cast<LONG>(std::lround(card.thumbRect.left * m_dpiScale + (availW - fitW) * 0.5f));
            const LONG dstT = static_cast<LONG>(std::lround(card.thumbRect.top * m_dpiScale + (availH - fitH) * 0.5f));
            DWM_THUMBNAIL_PROPERTIES tp{};
            tp.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
            tp.rcDestination = RECT{ dstL, dstT, dstL + static_cast<LONG>(std::lround(fitW)), dstT + static_cast<LONG>(std::lround(fitH)) };
            tp.opacity = 255;
            tp.fVisible = TRUE;
            tp.fSourceClientAreaOnly = FALSE;
            DwmUpdateThumbnailProperties(hThumb, &tp);
        }
        m_cards.push_back(std::move(card));
        curX += cardW + kGap;
    }

    m_hoverCard = -1;
    m_hoverClose = -1;
    m_visible = true;
    m_openedAtMs = GetTickCount64();
    m_leaveStartMs = 0;

    // 悬停出预览时不反复发送 VK_ESCAPE 关闭开始菜单，仅记录非开始菜单前景窗供安全守卫判断
    HWND fgNow = GetForegroundWindow();
    if (SystemEventMonitor::IsStartMenuOrSearchWindow(fgNow)) {
        m_openedFgHwnd = nullptr;
    } else {
        m_openedFgHwnd = fgNow;
    }

    // 渲染窗保持 m_bufW x m_bufH（零 SwapChain 抖动），Hit 窗精确收缩为 m_visW x m_visH 并紧贴最顶层
    SetWindowPos(m_hitHwnd, HWND_TOPMOST, px, py, m_visW, m_visH,
                 SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
    SetWindowPos(m_renderHwnd, m_hitHwnd, px, py, m_bufW, m_bufH,
                 SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);

    const int rPx = std::max(1, static_cast<int>(std::lround(16.0f * m_dpiScale)));
    HRGN rgn = CreateRoundRectRgn(0, 0, m_visW + 1, m_visH + 1, rPx * 2, rPx * 2);
    if (rgn) {
        if (!SetWindowRgn(m_hitHwnd, rgn, TRUE)) {
            DeleteObject(rgn);
        }
    }

    SetTimer(m_hitHwnd, kTimerSafetyGuard, 80, nullptr);
    ClickAuditLog::Instance().Log("PREVIEW", "Show singleton render=0x%p hit=0x%p vis=[%dx%d] buf=[%dx%d] cards=%zu",
                                  static_cast<void*>(m_renderHwnd), static_cast<void*>(m_hitHwnd),
                                  m_visW, m_visH, m_bufW, m_bufH, m_cards.size());
    Render();
}

void WindowPreviewPopup::Render() {
    if (!m_d2d || !m_swapChain || !m_targetBmp) return;
    using Microsoft::WRL::ComPtr;

    const float wDip = static_cast<float>(m_visW) / m_dpiScale;
    const float hDip = static_cast<float>(m_visH) / m_dpiScale;

    m_d2d->SetTarget(m_targetBmp.Get());
    m_d2d->BeginDraw();
    m_d2d->SetTransform(D2D1::Matrix3x2F::Identity());
    m_d2d->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    // 深邃苹果毛玻璃风格底板（仅绘制在 [0..wDip, 0..hDip] 可见区域内）
    const D2D1_RECT_F panel = D2D1::RectF(0.5f, 0.5f, wDip - 0.5f, hDip - 0.5f);
    ComPtr<ID2D1SolidColorBrush> bgBr, rimBr, cardBr, cardHovBr, titleBr, closeBgBr, closeHovBr;
    m_d2d->CreateSolidColorBrush(D2D1::ColorF(0.08f, 0.09f, 0.12f, 0.92f), &bgBr);
    m_d2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f), &rimBr);
    m_d2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f), &cardBr);
    m_d2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f), &cardHovBr);
    m_d2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.94f), &titleBr);
    m_d2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f), &closeBgBr);
    m_d2d->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.28f, 0.25f, 0.90f), &closeHovBr);

    if (bgBr) m_d2d->FillRoundedRectangle(D2D1::RoundedRect(panel, 16.0f, 16.0f), bgBr.Get());
    if (rimBr) m_d2d->DrawRoundedRectangle(D2D1::RoundedRect(panel, 16.0f, 16.0f), rimBr.Get(), 1.0f);

    for (int i = 0; i < static_cast<int>(m_cards.size()); ++i) {
        const auto& c = m_cards[static_cast<size_t>(i)];
        const bool hov = (i == m_hoverCard);
        if (hov ? cardHovBr : cardBr) {
            m_d2d->FillRoundedRectangle(D2D1::RoundedRect(c.cardRect, 10.0f, 10.0f), (hov ? cardHovBr : cardBr).Get());
        }
        float textL = c.cardRect.left + 8.0f;
        if (m_appIcon) {
            const D2D1_RECT_F iconR = D2D1::RectF(c.cardRect.left + 7.0f, c.cardRect.top + 6.0f,
                                                  c.cardRect.left + 21.0f, c.cardRect.top + 20.0f);
            m_d2d->DrawBitmap(m_appIcon.Get(), iconR);
            textL = iconR.right + 6.0f;
        }
        if (titleBr && m_titleFmt) {
            const D2D1_RECT_F tr = D2D1::RectF(textL, c.cardRect.top + 4.0f, c.closeRect.left - 4.0f, c.cardRect.top + 22.0f);
            m_d2d->DrawTextW(c.title.c_str(), static_cast<UINT32>(c.title.size()), m_titleFmt.Get(), tr, titleBr.Get());
        }
        const bool hovClose = (i == m_hoverClose);
        if (hovClose ? closeHovBr : closeBgBr) {
            const float cx = (c.closeRect.left + c.closeRect.right) * 0.5f;
            const float cy = (c.closeRect.top + c.closeRect.bottom) * 0.5f;
            m_d2d->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 8.0f, 8.0f), (hovClose ? closeHovBr : closeBgBr).Get());
            if (titleBr) {
                m_d2d->DrawLine(D2D1::Point2F(cx - 3.2f, cy - 3.2f), D2D1::Point2F(cx + 3.2f, cy + 3.2f), titleBr.Get(), 1.25f);
                m_d2d->DrawLine(D2D1::Point2F(cx + 3.2f, cy - 3.2f), D2D1::Point2F(cx - 3.2f, cy + 3.2f), titleBr.Get(), 1.25f);
            }
        }
    }

    if (SUCCEEDED(m_d2d->EndDraw())) {
        HRESULT hr = m_swapChain->Present(0, 0);
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
            if (m_ctx) m_ctx->HandleDeviceLost();
            return;
        }
        if (SUCCEEDED(hr) && m_ctx && m_ctx->Graphics().DCompDevice()) {
            m_ctx->Graphics().DCompDevice()->Commit();
        }
    }
}

namespace {
std::atomic<bool> g_ncmCdpSyncEnabled{ false };
}

void WindowPreviewPopup::SetNcmCdpSyncEnabled(bool enabled) {
    g_ncmCdpSyncEnabled.store(enabled, std::memory_order_release);
}

bool WindowPreviewPopup::IsNcmCdpSyncEnabled() {
    return g_ncmCdpSyncEnabled.load(std::memory_order_acquire);
}

void WindowPreviewPopup::MinimizeWindowReliably(HWND target) {
    if (!target || !IsWindow(target) || IsIconic(target)) {
        return;
    }
    // 仅发一次干净的 WM_SYSCOMMAND / SC_MINIMIZE，完整保留 WPF_RESTORETOMAXIMIZED，绝不叠加双指令打架
    PostMessageW(target, WM_SYSCOMMAND, SC_MINIMIZE, 0);

    // 仅在显式开启 --debug-audit 时执行残影审计，Release 默认零线程零 EnumWindows 开销
    if (!ClickAuditLog::Instance().IsEnabled()) {
        return;
    }
    WorkerPool::Instance().Post([target]() {
        auto auditOnce = [target](int delayMs) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
            if (!ClickAuditLog::Instance().IsEnabled()) return;
            const RECT roi{ 0, 0, 1000, 600 };
            struct Ctx { RECT roi; int count = 0; } ctx{ roi, 0 };
            EnumWindows([](HWND h, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<Ctx*>(lp);
                if (!IsWindowVisible(h) || IsIconic(h)) return TRUE;
                RECT rc{};
                if (!GetWindowRect(h, &rc)) return TRUE;
                if ((rc.right - rc.left) <= 2 || (rc.bottom - rc.top) <= 2) return TRUE;
                RECT inter{};
                if (!IntersectRect(&inter, &rc, &c->roi)) return TRUE;
                wchar_t cls[64]{};
                GetClassNameW(h, cls, ARRAYSIZE(cls));
                if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
                    wcscmp(cls, L"LiquidGlassWallpaperBg") == 0) {
                    return TRUE;
                }
                DWORD pid = 0;
                GetWindowThreadProcessId(h, &pid);
                char clsUtf8[128]{};
                WideCharToMultiByte(CP_UTF8, 0, cls, -1, clsUtf8, sizeof(clsUtf8), nullptr, nullptr);
                if (c->count < 6) {
                    ClickAuditLog::Instance().Log("PHANTOM_AUDIT",
                        "hwnd=0x%p pid=%lu cls=%s rect=(%ld,%ld)-(%ld,%ld)[%ldx%ld]",
                        static_cast<void*>(h), static_cast<unsigned long>(pid), clsUtf8,
                        rc.left, rc.top, rc.right, rc.bottom, rc.right - rc.left, rc.bottom - rc.top);
                }
                ++c->count;
                return TRUE;
            }, reinterpret_cast<LPARAM>(&ctx));
            ClickAuditLog::Instance().Log("PHANTOM_AUDIT", "done after %dms target=0x%p visibleInTopLeft=%d",
                                          delayMs, static_cast<void*>(target), ctx.count);
        };
        auditOnce(150);
        auditOnce(350);
    });
}

void WindowPreviewPopup::ForceActivateWindowAsync(HWND target, const std::wstring& fallbackExePath, int launchShowCmd) {
    const int safeShowCmd = (launchShowCmd == SW_SHOWMAXIMIZED || launchShowCmd == SW_SHOWMINNOACTIVE)
        ? launchShowCmd : SW_SHOWDEFAULT;
    const bool allowNcmCdp = g_ncmCdpSyncEnabled.load(std::memory_order_acquire);
    if (!target || !IsWindow(target)) {
        if (!fallbackExePath.empty()) {
            const bool dismissed = SystemEventMonitor::DismissStartMenuIfOpen();
            WorkerPool::Instance().Post([p = fallbackExePath, dismissed, safeShowCmd, allowNcmCdp]() {
                if (dismissed) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(35));
                }
                std::wstring lowP = p;
                for (wchar_t& ch : lowP) if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
                const bool isNcm = allowNcmCdp && (lowP.find(L"cloudmusic.exe") != std::wstring::npos);
                std::wstring dir;
                const size_t sep = p.find_last_of(L"\\/");
                if (sep != std::wstring::npos) dir = p.substr(0, sep);
                ShellExecuteW(nullptr, L"open", p.c_str(),
                              isNcm ? L"--remote-debugging-port=9222" : nullptr,
                              dir.empty() ? nullptr : dir.c_str(), safeShowCmd);
            });
        }
        return;
    }

    HWND fgBefore = GetForegroundWindow();
    const bool dismissedStart = SystemEventMonitor::DismissStartMenuIfOpen();
    const bool wasIconic = IsIconic(target) != FALSE;
    const bool wasVis = IsWindowVisible(target) != FALSE;
    WINDOWPLACEMENT wpInit{};
    wpInit.length = sizeof(wpInit);
    const bool restoreToMax = wasIconic && GetWindowPlacement(target, &wpInit) &&
                              ((wpInit.flags & WPF_RESTORETOMAXIMIZED) != 0);
    ClickAuditLog::Instance().Log("ACTIVATE", "target=0x%p iconic=%d restoreMax=%d vis=%d fgBefore=0x%p dismissedStart=%d",
                                  static_cast<void*>(target), wasIconic ? 1 : 0, restoreToMax ? 1 : 0,
                                  wasVis ? 1 : 0, static_cast<void*>(fgBefore), dismissedStart ? 1 : 0);

    // 全部跨进程窗口激活/还原操作交由共享线程池执行，UI 主线程 0ms 返回
    WorkerPool::Instance().Post([target, fallbackExePath, safeShowCmd, dismissedStart, wasIconic, allowNcmCdp]() {
        auto doBringToFrontBg = [](HWND hw, bool allowRestoreIfIconic, bool allowSwitchToFallback, bool useShowWindowFallback) {
            if (!hw || !IsWindow(hw)) return;
            bool issuedAsyncRestore = false;
            bool uipiBlocked = false;
            if (allowRestoreIfIconic && IsIconic(hw)) {
                WINDOWPLACEMENT wp{};
                wp.length = sizeof(wp);
                const bool maxFlag = GetWindowPlacement(hw, &wp) &&
                                     (((wp.flags & WPF_RESTORETOMAXIMIZED) != 0) || wp.showCmd == SW_SHOWMAXIMIZED);
                if (!useShowWindowFallback) {
                    if (!PostMessageW(hw, WM_SYSCOMMAND, SC_RESTORE, 0)) {
                        if (GetLastError() == ERROR_ACCESS_DENIED) {
                            uipiBlocked = true;
                        }
                        ShowWindowAsync(hw, maxFlag ? SW_SHOWMAXIMIZED : SW_RESTORE);
                    }
                } else {
                    ShowWindowAsync(hw, maxFlag ? SW_SHOWMAXIMIZED : SW_RESTORE);
                }
                issuedAsyncRestore = true;
            } else if (!IsIconic(hw) && !IsWindowVisible(hw)) {
                ShowWindowAsync(hw, SW_SHOW);
            }

            AllowSetForegroundWindow(ASFW_ANY);
            const BOOL fgOk = SetForegroundWindow(hw);

            if ((allowSwitchToFallback || uipiBlocked) && (IsIconic(hw) || !fgOk || GetForegroundWindow() != hw)) {
                if (IsIconic(hw) || !issuedAsyncRestore) {
                    SwitchToThisWindow(hw, TRUE);
                    ClickAuditLog::Instance().Log("ACTIVATE_FALLBACK", "SwitchToThisWindow target=0x%p iconic=%d zoomed=%d uipi=%d",
                                                  static_cast<void*>(hw), IsIconic(hw) ? 1 : 0, IsZoomed(hw) ? 1 : 0, uipiBlocked ? 1 : 0);
                }
            }
        };

        if (dismissedStart) {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            if (!IsWindow(target)) return;
        }
        doBringToFrontBg(target, true, false, false);

        std::this_thread::sleep_for(std::chrono::milliseconds(85));
        if (!IsWindow(target)) return;
        if (IsIconic(target)) {
            doBringToFrontBg(target, true, true, true);
        } else if (GetForegroundWindow() != target) {
            doBringToFrontBg(target, false, true, false);
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(75));
        if (!IsWindow(target)) return;
        if (!IsWindowVisible(target) && !fallbackExePath.empty()) {
            std::wstring lowP = fallbackExePath;
            for (wchar_t& ch : lowP) if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
            const bool isNcm = allowNcmCdp && (lowP.find(L"cloudmusic.exe") != std::wstring::npos);
            std::wstring dir;
            const size_t sep = fallbackExePath.find_last_of(L"\\/");
            if (sep != std::wstring::npos) dir = fallbackExePath.substr(0, sep);
            ShellExecuteW(nullptr, L"open", fallbackExePath.c_str(),
                          isNcm ? L"--remote-debugging-port=9222" : nullptr,
                          dir.empty() ? nullptr : dir.c_str(), safeShowCmd);
        } else if (IsIconic(target) || (wasIconic && GetForegroundWindow() != target)) {
            if (IsIconic(target)) {
                SwitchToThisWindow(target, TRUE);
                SetForegroundWindow(target);
                ClickAuditLog::Instance().Log("ACTIVATE_FALLBACK", "SwitchTo+SetFg target=0x%p iconicAfter=%d",
                                              static_cast<void*>(target), IsIconic(target) ? 1 : 0);
            } else {
                doBringToFrontBg(target, false, true, false);
            }
        }
    });
}

void WindowPreviewPopup::ActivateWindowAsync(HWND target) {
    ForceActivateWindowAsync(target, m_activeReq.appPath);
}

LRESULT CALLBACK WindowPreviewPopup::PeekWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void WindowPreviewPopup::HideLivePeek() {
    if (m_hitHwnd) {
        KillTimer(m_hitHwnd, kTimerPeekShow);
    }
    m_pendingPeekTargetHwnd = nullptr;
    m_peekTargetHwnd = nullptr;
    if (m_peekThumb) {
        DwmUnregisterThumbnail(m_peekThumb);
        m_peekThumb = nullptr;
    }
    if (m_peekD2d && m_peekSwapChain && m_peekTargetBmp) {
        m_peekD2d->SetTarget(m_peekTargetBmp.Get());
        m_peekD2d->BeginDraw();
        m_peekD2d->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
        if (SUCCEEDED(m_peekD2d->EndDraw())) {
            m_peekSwapChain->Present(0, 0);
            if (m_ctx && m_ctx->Graphics().DCompDevice()) {
                m_ctx->Graphics().DCompDevice()->Commit();
            }
        }
    }
    if (m_peekHwnd && IsWindowVisible(m_peekHwnd)) {
        ShowWindow(m_peekHwnd, SW_HIDE);
    }
}

void WindowPreviewPopup::OnTargetWindowMinimizedOrDestroyed(HWND targetHwnd) {
    if (!targetHwnd) {
        return;
    }
    if (m_peekTargetHwnd == targetHwnd || m_pendingPeekTargetHwnd == targetHwnd) {
        HideLivePeek();
    }
    if (!m_visible) {
        return;
    }
    bool touched = false;
    for (auto& c : m_cards) {
        if (c.targetHwnd == targetHwnd) {
            if (c.thumb) {
                DwmUnregisterThumbnail(c.thumb);
                c.thumb = nullptr;
            }
            touched = true;
        }
    }
    if (touched) {
        if (m_cards.size() <= 1) {
            HideImmediate();
        } else {
            PreviewRequest nextReq = m_activeReq;
            nextReq.windows.erase(std::remove(nextReq.windows.begin(), nextReq.windows.end(), targetHwnd), nextReq.windows.end());
            if (nextReq.windows.empty()) {
                HideImmediate();
            } else {
                CommitShow(nextReq);
            }
        }
    }
}

void WindowPreviewPopup::ShowLivePeek(HWND targetHwnd) {
    if (!m_ctx || !targetHwnd || !IsWindow(targetHwnd)) {
        HideLivePeek();
        return;
    }
    if (m_peekHwnd && IsWindowVisible(m_peekHwnd) && m_peekTargetHwnd == targetHwnd && m_peekThumb) {
        return;
    }

    const RECT monRc = m_activeReq.monitorRect;
    const int monW = monRc.right - monRc.left;
    const int monH = monRc.bottom - monRc.top;
    if (monW <= 0 || monH <= 0) {
        return;
    }

    if (m_peekThumb) {
        DwmUnregisterThumbnail(m_peekThumb);
        m_peekThumb = nullptr;
    }
    m_peekTargetHwnd = targetHwnd;

    if (!m_peekHwnd) {
        HINSTANCE hInst = m_ctx->Instance();
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &WindowPreviewPopup::PeekWndProc;
        wc.hInstance = hInst;
        wc.lpszClassName = L"VellumGlobalPeekHwnd";
        RegisterClassExW(&wc);

        m_peekHwnd = CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
            L"VellumGlobalPeekHwnd", L"", WS_POPUP,
            monRc.left, monRc.top, monW, monH,
            nullptr, nullptr, hInst, this);
        if (!m_peekHwnd) {
            m_peekTargetHwnd = nullptr;
            return;
        }
        m_ctx->ApplyCaptureAffinity(m_peekHwnd);
    }

    if (m_peekDcompVisual && (m_peekMonW != monW || m_peekMonH != monH)) {
        if (IDCompositionDesktopDevice* dcomp = m_ctx->Graphics().DCompDevice()) {
            Microsoft::WRL::ComPtr<IDCompositionScaleTransform> scaleXf;
            if (SUCCEEDED(dcomp->CreateScaleTransform(&scaleXf))) {
                scaleXf->SetScaleX(static_cast<float>(monW) / 4.0f);
                scaleXf->SetScaleY(static_cast<float>(monH) / 4.0f);
                m_peekDcompVisual->SetTransform(scaleXf.Get());
                dcomp->Commit();
                m_peekMonW = monW;
                m_peekMonH = monH;
            }
        }
    }

    if (!m_peekSwapChain) {
        auto& g = m_ctx->Graphics();
        Microsoft::WRL::ComPtr<IDXGISurface> surf;
        if (g.CreateD2DDeviceContext(m_peekD2d) &&
            g.CreateSwapChainForComposition(4, 4, m_peekSwapChain) &&
            SUCCEEDED(m_peekSwapChain->GetBuffer(0, IID_PPV_ARGS(&surf)))) {
            D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            if (SUCCEEDED(m_peekD2d->CreateBitmapFromDxgiSurface(surf.Get(), &props, &m_peekTargetBmp))) {
                m_peekD2d->SetTarget(m_peekTargetBmp.Get());
                m_peekD2d->BeginDraw();
                m_peekD2d->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.22f));
                if (SUCCEEDED(m_peekD2d->EndDraw())) {
                    m_peekSwapChain->Present(0, 0);
                }
            }
            if (IDCompositionDesktopDevice* dcomp = g.DCompDevice()) {
                Microsoft::WRL::ComPtr<IDCompositionScaleTransform> scaleXf;
                if (SUCCEEDED(dcomp->CreateTargetForHwnd(m_peekHwnd, FALSE, &m_peekDcompTarget)) &&
                    SUCCEEDED(dcomp->CreateVisual(&m_peekDcompVisual)) &&
                    SUCCEEDED(dcomp->CreateScaleTransform(&scaleXf))) {
                    scaleXf->SetScaleX(static_cast<float>(monW) / 4.0f);
                    scaleXf->SetScaleY(static_cast<float>(monH) / 4.0f);
                    m_peekMonW = monW;
                    m_peekMonH = monH;
                    m_peekDcompVisual->SetTransform(scaleXf.Get());
                    m_peekDcompVisual->SetContent(m_peekSwapChain.Get());
                    m_peekDcompTarget->SetRoot(m_peekDcompVisual.Get());
                    dcomp->Commit();
                }
            }
        }
    }

    if (m_peekD2d && m_peekSwapChain && m_peekTargetBmp) {
        m_peekD2d->SetTarget(m_peekTargetBmp.Get());
        m_peekD2d->BeginDraw();
        m_peekD2d->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.22f));
        if (SUCCEEDED(m_peekD2d->EndDraw())) {
            m_peekSwapChain->Present(0, 0);
            if (m_ctx && m_ctx->Graphics().DCompDevice()) {
                m_ctx->Graphics().DCompDevice()->Commit();
            }
        }
    }

    RECT targetRc{};
    if (IsIconic(targetHwnd)) {
        WINDOWPLACEMENT wp{};
        wp.length = sizeof(wp);
        if (GetWindowPlacement(targetHwnd, &wp)) {
            HMONITOR hm = MonitorFromWindow(targetHwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            const bool hasMi = GetMonitorInfoW(hm, &mi) != FALSE;
            if ((wp.flags & WPF_RESTORETOMAXIMIZED) != 0 && hasMi) {
                targetRc = mi.rcWork;
            } else {
                targetRc = wp.rcNormalPosition;
                if (hasMi) {
                    OffsetRect(&targetRc, mi.rcWork.left - mi.rcMonitor.left, mi.rcWork.top - mi.rcMonitor.top);
                }
            }
        }
    } else {
        if (FAILED(DwmGetWindowAttribute(targetHwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &targetRc, sizeof(targetRc)))) {
            GetWindowRect(targetHwnd, &targetRc);
        }
    }
    if (targetRc.right <= targetRc.left || targetRc.bottom <= targetRc.top) {
        targetRc = monRc;
    }

    if (SUCCEEDED(DwmRegisterThumbnail(m_peekHwnd, targetHwnd, &m_peekThumb)) && m_peekThumb) {
        DWM_THUMBNAIL_PROPERTIES tp{};
        tp.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
        tp.rcDestination = RECT{
            targetRc.left - monRc.left,
            targetRc.top - monRc.top,
            targetRc.right - monRc.left,
            targetRc.bottom - monRc.top
        };
        tp.opacity = 255;
        tp.fVisible = TRUE;
        tp.fSourceClientAreaOnly = FALSE;
        DwmUpdateThumbnailProperties(m_peekThumb, &tp);
    }

    // 严格 Z 序：GlobalPreviewHit > GlobalPreviewRender > PeekOverlay > 普通/游戏窗口
    SetWindowPos(m_peekHwnd, HWND_TOPMOST, monRc.left, monRc.top, monW, monH,
                 SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
    if (m_hitHwnd && IsWindowVisible(m_hitHwnd)) {
        SetWindowPos(m_hitHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        if (m_renderHwnd) {
            SetWindowPos(m_renderHwnd, m_hitHwnd, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            SetWindowPos(m_peekHwnd, m_renderHwnd, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
    }
    ClickAuditLog::Instance().Log("PREVIEW", "ShowLivePeek target=0x%p peek=0x%p",
                                  static_cast<void*>(targetHwnd), static_cast<void*>(m_peekHwnd));
}

LRESULT CALLBACK WindowPreviewPopup::RenderWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK WindowPreviewPopup::HitWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    WindowPreviewPopup* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<WindowPreviewPopup*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self) self->m_hitHwnd = hwnd;
    } else {
        self = reinterpret_cast<WindowPreviewPopup*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleHitMessage(msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT WindowPreviewPopup::HandleTimerMessage(UINT_PTR timerId) {
    if (timerId == kTimerDebounceShow) {
        KillTimer(m_hitHwnd, kTimerDebounceShow);
        if (m_hasPendingReq) {
            PreviewRequest req = std::move(m_pendingReq);
            m_hasPendingReq = false;
            CommitShow(req);
        }
        return 0;
    }
    if (timerId == kTimerDelayedHide) {
        KillTimer(m_hitHwnd, kTimerDelayedHide);
        POINT pt{};
        GetCursorPos(&pt);
        RECT pr{};
        const bool inPreview = m_hitHwnd && IsWindowVisible(m_hitHwnd) && GetWindowRect(m_hitHwnd, &pr) && PtInRect(&pr, pt);
        if (!inPreview) {
            HideImmediate();
        }
        return 0;
    }
    if (timerId == kTimerPeekShow) {
        KillTimer(m_hitHwnd, kTimerPeekShow);
        if (m_visible && !m_suppressPeekUntilMove && m_pendingPeekTargetHwnd && m_hoverCard >= 0 && m_hoverClose < 0) {
            ShowLivePeek(m_pendingPeekTargetHwnd);
        }
        return 0;
    }
    if (timerId == kTimerSafetyGuard) {
        if (!m_visible || !m_hitHwnd) {
            KillTimer(m_hitHwnd, kTimerSafetyGuard);
            return 0;
        }
        HWND curFg = GetForegroundWindow();
        if (m_openedFgHwnd && (GetTickCount64() - m_openedAtMs) > 300 &&
            curFg != m_openedFgHwnd && curFg != m_hitHwnd && curFg != m_renderHwnd &&
            !SystemEventMonitor::IsStartMenuOrSearchWindow(curFg)) {
            HideImmediate();
            return 0;
        }
        POINT pt{};
        GetCursorPos(&pt);
        RECT popRc{};
        GetWindowRect(m_hitHwnd, &popRc);
        const RECT& trigRc = m_activeReq.triggerRect;
        const RECT bridgeRc{
            std::min(trigRc.left, popRc.left),
            std::min(popRc.bottom, trigRc.top),
            std::max(trigRc.right, popRc.right),
            std::max(popRc.bottom, trigRc.top)
        };
        const bool inSafe = PtInRect(&popRc, pt) || PtInRect(&trigRc, pt) || PtInRect(&bridgeRc, pt);
        if (inSafe) {
            m_leaveStartMs = 0;
        } else {
            const ULONGLONG now = GetTickCount64();
            if (m_leaveStartMs == 0) m_leaveStartMs = now;
            else if (now - m_leaveStartMs >= 260) {
                HideImmediate();
            }
        }
        return 0;
    }
    return 0;
}

LRESULT WindowPreviewPopup::HandleHitMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_NCHITTEST:
        return HTCLIENT;
    case WM_ERASEBKGND: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        RECT rc{};
        GetClientRect(m_hitHwnd, &rc);
        FillRect(hdc, &rc, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        return 1;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(m_hitHwnd, &ps);
        FillRect(hdc, &ps.rcPaint, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        EndPaint(m_hitHwnd, &ps);
        return 0;
    }
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_DPICHANGED: {
        const UINT newDpi = HIWORD(wParam);
        if (newDpi >= 72) {
            m_dpiScale = static_cast<float>(newDpi) / 96.0f;
            if (m_d2d) {
                const float dpi = 96.0f * m_dpiScale;
                m_d2d->SetDpi(dpi, dpi);
            }
            if (m_visible) {
                PreviewRequest req = m_activeReq;
                req.dpiScale = m_dpiScale;
                CommitShow(req);
            }
        }
        return 0;
    }

    case WM_TIMER:
        return HandleTimerMessage(wParam);

    case WM_MOUSEMOVE: {
        KillTimer(m_hitHwnd, kTimerDelayedHide);
        m_leaveStartMs = 0;
        if (!m_trackingLeave) {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = m_hitHwnd;
            TrackMouseEvent(&tme);
            m_trackingLeave = true;
        }
        const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        int hovCard = -1, hovClose = -1;
        for (int i = 0; i < static_cast<int>(m_cards.size()); ++i) {
            const auto& c = m_cards[static_cast<size_t>(i)];
            if (PtInRectF(c.cardRect, xDip, yDip)) {
                hovCard = i;
                if (PtInRectF(c.closeRect, xDip, yDip)) hovClose = i;
                break;
            }
        }
        if (hovCard != m_hoverCard || hovClose != m_hoverClose) {
            m_suppressPeekUntilMove = false;
            m_hoverCard = hovCard;
            m_hoverClose = hovClose;
            KillTimer(m_hitHwnd, kTimerPeekShow);
            if (hovCard >= 0 && hovClose < 0 && static_cast<size_t>(hovCard) < m_cards.size()) {
                HWND target = m_cards[static_cast<size_t>(hovCard)].targetHwnd;
                m_pendingPeekTargetHwnd = target;
                if (m_peekHwnd && IsWindowVisible(m_peekHwnd)) {
                    ShowLivePeek(target);
                } else {
                    SetTimer(m_hitHwnd, kTimerPeekShow, kPeekDelayMs, nullptr);
                }
            } else {
                HideLivePeek();
            }
            Render();
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        m_trackingLeave = false;
        m_hoverCard = -1;
        m_hoverClose = -1;
        HideLivePeek();
        Render();
        SetTimer(m_hitHwnd, kTimerDelayedHide, 250, nullptr);
        return 0;

    case WM_LBUTTONDOWN:
        // 点击第一毫秒立即取消待触发 LivePeek 并隐藏大屏预览，杜绝事后 7~15ms 抢跑闪屏
        m_suppressPeekUntilMove = true;
        HideLivePeek();
        ClickAuditLog::Instance().Log("HIT", "GlobalPreviewHit WM_LBUTTONDOWN pt=(%d,%d) cap=0x%p hwnd=0x%p",
                                      GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam),
                                      static_cast<void*>(GetCapture()), static_cast<void*>(m_hitHwnd));
        return 0;

    case WM_LBUTTONUP: {
        const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        for (size_t i = 0; i < m_cards.size(); ++i) {
            const auto& c = m_cards[i];
            if (PtInRectF(c.closeRect, xDip, yDip)) {
                HWND target = c.targetHwnd;
                auto onClosed = m_activeReq.onWindowClosed;
                PreviewRequest nextReq = m_activeReq;
                // 第一毫秒立即注销缩略图并清屏隐藏 LivePeek，再优雅发送 WM_CLOSE
                HideLivePeek();
                nextReq.windows.erase(std::remove(nextReq.windows.begin(), nextReq.windows.end(), target), nextReq.windows.end());
                if (nextReq.windows.empty()) {
                    HideImmediate();
                } else {
                    CommitShow(nextReq);
                }
                if (target && IsWindow(target)) {
                    // 仅向目标单窗口发送优雅关闭指令，严禁使用 runas taskkill 误杀整个多标签管理员进程或触发杀软告警
                    PostMessageW(target, WM_CLOSE, 0, 0);
                }
                if (onClosed) onClosed(target);
                return 0;
            }
            if (PtInRectF(c.cardRect, xDip, yDip)) {
                HWND target = c.targetHwnd;
                auto onAct = m_activeReq.onWindowActivated;
                HideImmediate();
                ActivateWindowAsync(target);
                if (onAct) onAct(target);
                return 0;
            }
        }
        return 0;
    }

    default:
        break;
    }
    return DefWindowProcW(m_hitHwnd, msg, wParam, lParam);
}

} // namespace lg
