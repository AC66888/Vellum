#include "modules/control_center/ControlCenterModule.h"
#include "core/AppContext.h"
#include "core/GlassBackdrop.h"
#include "core/WorkerPool.h"

#include <dwmapi.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace lg {

namespace {
constexpr wchar_t kCcOverlayClass[] = L"VellumControlCenterOverlay";

bool PtInRectF(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

constexpr D2D1_RECT_F kWifiTile   = { 16.0f, 16.0f, 178.0f, 78.0f };
constexpr D2D1_RECT_F kBtTile     = { 190.0f, 16.0f, 352.0f, 78.0f };
constexpr D2D1_RECT_F kPowerCard  = { 16.0f, 88.0f, 352.0f, 134.0f };
constexpr D2D1_RECT_F kVolCard    = { 16.0f, 144.0f, 352.0f, 214.0f };
constexpr D2D1_RECT_F kMuteBtn    = { 28.0f, 176.0f, 56.0f, 204.0f };
constexpr D2D1_RECT_F kVolSlider  = { 62.0f, 176.0f, 298.0f, 204.0f };
constexpr D2D1_RECT_F kBrightCard = { 16.0f, 224.0f, 352.0f, 294.0f };
constexpr D2D1_RECT_F kBrightSlider = { 28.0f, 256.0f, 298.0f, 284.0f };
constexpr D2D1_RECT_F kBottomCard = { 16.0f, 304.0f, 352.0f, 504.0f };

D2D1_RECT_F GetPowerSegRect(int idx) {
    const float left = 112.0f;
    const float right = 342.0f;
    const float w = (right - left) / 3.0f;
    return D2D1::RectF(left + idx * w, 96.0f, left + (idx + 1) * w - 4.0f, 126.0f);
}

D2D1_RECT_F GetBottomTabRect(int idx) {
    const float left = kBottomCard.left + 10.0f;
    const float right = kBottomCard.right - 10.0f;
    const float w = (right - left) / 3.0f;
    return D2D1::RectF(left + idx * w, kBottomCard.top + 8.0f, left + (idx + 1) * w - 3.0f, kBottomCard.top + 34.0f);
}

constexpr float kListTopY = kBottomCard.top + 42.0f;
constexpr float kListRowH = 34.0f;
constexpr float kListRowGap = 4.0f;
constexpr int kMaxListVisible = 4;

D2D1_RECT_F GetListRowRect(int row) {
    const float y = kListTopY + static_cast<float>(row) * (kListRowH + kListRowGap);
    return D2D1::RectF(kBottomCard.left + 10.0f, y, kBottomCard.right - 10.0f, y + kListRowH);
}

D2D1_RECT_F GetMixerSliderRect(const D2D1_RECT_F& rowRect) {
    return D2D1::RectF(rowRect.left + 126.0f, rowRect.top + 9.0f, rowRect.right - 42.0f, rowRect.bottom - 9.0f);
}

D2D1_RECT_F GetMixerMuteRect(const D2D1_RECT_F& rowRect) {
    return D2D1::RectF(rowRect.left + 98.0f, rowRect.top + 4.0f, rowRect.left + 122.0f, rowRect.bottom - 4.0f);
}

} // namespace

ControlCenterModule::~ControlCenterModule() {
    Shutdown();
}

bool ControlCenterModule::Init(AppContext& ctx) {
    m_ctx = &ctx;
    m_isLightTheme = ctx.IsLightTheme();
    ctx.RegisterTransientPopupCloser(this, [this]() {
        if (m_isOpen) {
            DestroyPanelNow();
        }
    });
    return true;
}

void ControlCenterModule::Shutdown() {
    if (m_ctx) {
        m_ctx->UnregisterTransientPopupCloser(this);
    }
    DestroyPanelNow();
    m_ctx = nullptr;
}

void ControlCenterModule::Toggle() {
    if (!m_ctx) {
        return;
    }
    if (m_isOpen) {
        if (m_closing) {
            DestroyPanelNow();
        } else {
            CloseAnimated();
        }
    } else {
        OpenPanel();
    }
}

void ControlCenterModule::CloseAnimated() {
    if (!m_isOpen || m_closing) {
        return;
    }
    m_closing = true;
    m_draggingSlider = 0;
    m_draggingAppPid = 0;
    m_openProgress.target = 0.0f;
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

void ControlCenterModule::RefreshNetworkAndPowerAsync() {
    if (!m_asyncData) return;
    auto st = m_asyncData;
    WorkerPool::Instance().Post([st]() {
        if (!st->alive.load(std::memory_order_acquire)) return;
        WifiStatusInfo wifi = NetworkHelper::QueryCurrentWifi();
        auto list = NetworkHelper::QueryAvailableWifiNetworks();
        const int pm = NetworkHelper::QueryPowerOverlayMode();
        if (!st->alive.load(std::memory_order_acquire)) return;
        {
            std::lock_guard<std::mutex> lock(st->mtx);
            st->wifi = std::move(wifi);
            st->wifiList = std::move(list);
            st->powerMode = pm;
        }
        HWND hwnd = st->notifyHwnd;
        if (hwnd && IsWindow(hwnd)) {
            PostMessageW(hwnd, kMsgAsyncStatusReady, 0, 0);
        }
    });
}

bool ControlCenterModule::OpenPanel() {
    if (!m_ctx) {
        return false;
    }
    if (m_isOpen && m_overlayHwnd) {
        m_ctx->NotifyTransientPopupOpened(this);
        m_closing = false;
        m_openProgress.target = 1.0f;
        SetForegroundWindow(m_overlayHwnd);
        m_ctx->Audio().RefreshDevices();
        m_ctx->Audio().RefreshAppSessions();
        RefreshNetworkAndPowerAsync();
        m_ctx->RequestFrame();
        return true;
    }

    m_ctx->NotifyTransientPopupOpened(this);
    m_isLightTheme = m_ctx->CurrentThemePalette().isLight;
    HINSTANCE hInst = m_ctx->Instance();

    WNDCLASSEXW wcOverlay{};
    wcOverlay.cbSize = sizeof(wcOverlay);
    wcOverlay.lpfnWndProc = &ControlCenterModule::OverlayWndProc;
    wcOverlay.hInstance = hInst;
    wcOverlay.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wcOverlay.lpszClassName = kCcOverlayClass;
    RegisterClassExW(&wcOverlay);

    m_overlayHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kCcOverlayClass,
        L"VellumControlCenter",
        WS_POPUP,
        0, 0, 100, 100,
        nullptr,
        nullptr,
        hInst,
        this);
    if (!m_overlayHwnd) {
        DestroyPanelNow();
        return false;
    }

    m_ctx->ApplyCaptureAffinity(m_overlayHwnd);
    const COLORREF noBorder = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(m_overlayHwnd, DWMWA_BORDER_COLOR, &noBorder, sizeof(noBorder));
    const DWM_WINDOW_CORNER_PREFERENCE noRound = DWMWCP_DONOTROUND;
    DwmSetWindowAttribute(m_overlayHwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &noRound, sizeof(noRound));

    // 跟随当前鼠标所在显示器（支持副屏呼出控制中心）
    POINT cursorPt{};
    GetCursorPos(&cursorPt);
    HMONITOR hMon = MonitorFromPoint(cursorPt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);

    m_dpiScale = static_cast<float>(GetDpiForWindow(m_overlayHwnd)) / 96.0f;
    m_widthPx = static_cast<int>(std::lround(kPanelW * m_dpiScale));
    m_heightPx = static_cast<int>(std::lround(kPanelH * m_dpiScale));

    const int margin = static_cast<int>(std::lround(16.0f * m_dpiScale));
    const int bottomLift = static_cast<int>(std::lround(84.0f * m_dpiScale));
    m_baseX = mi.rcWork.right - m_widthPx - margin;
    m_baseY = std::max<int>(mi.rcWork.top + margin, mi.rcWork.bottom - m_heightPx - bottomLift);

    if (!CreateRenderResources() || !CreateTextFormats()) {
        DestroyPanelNow();
        return false;
    }

    // 订阅 AppContext 共享单一 Audio / Brightness 实例，彻底同步所有入口状态
    m_ctx->Audio().RefreshDevices();
    m_ctx->Audio().RefreshAppSessions();
    m_ctx->Audio().AddListener(this, [this]() {
        if (m_isOpen && m_ctx) m_ctx->RequestFrame();
    });
    m_ctx->Brightness().AddListener(this, [this]() {
        if (m_isOpen && m_ctx) m_ctx->RequestFrame();
    });

    m_asyncData = std::make_shared<AsyncStatusData>();
    m_asyncData->notifyHwnd = m_overlayHwnd;
    RefreshNetworkAndPowerAsync();

    m_isOpen = true;
    m_closing = false;
    m_listScroll = 0;
    m_openProgress.Snap(0.0f);
    m_openProgress.target = 1.0f;

    SyncWindowBounds(0.0f);
    ShowWindow(m_overlayHwnd, SW_SHOW);
    SetForegroundWindow(m_overlayHwnd);
    SetFocus(m_overlayHwnd);

    m_ctx->RequestFrame();
    return true;
}

void ControlCenterModule::DestroyPanelNow() {
    if (m_asyncData) {
        m_asyncData->alive.store(false, std::memory_order_release);
        m_asyncData->notifyHwnd = nullptr;
        m_asyncData.reset();
    }
    if (m_ctx) {
        m_ctx->Audio().RemoveListener(this);
        m_ctx->Brightness().RemoveListener(this);
    }

    m_fluentFmt.Reset();
    m_subFmt.Reset();
    m_labelFmt.Reset();
    m_titleFmt.Reset();
    ReleaseRenderResources();

    if (m_overlayHwnd) {
        DestroyWindow(m_overlayHwnd);
        m_overlayHwnd = nullptr;
    }

    bool wasOpen = m_isOpen;
    m_isOpen = false;
    m_closing = false;
    m_draggingSlider = 0;
    m_draggingAppPid = 0;

    if (wasOpen && m_ctx) {
        m_ctx->TrimProcessMemory();
    }
}

bool ControlCenterModule::CreateRenderResources() {
    ReleaseRenderResources();
    if (!m_ctx || !m_overlayHwnd) {
        return false;
    }
    auto& g = m_ctx->Graphics();
    if (!g.CreateD2DDeviceContext(m_d2dContext) ||
        !g.CreateSwapChainForComposition(static_cast<UINT>(m_widthPx), static_cast<UINT>(m_heightPx), m_swapChain) ||
        !BindBackBuffer()) {
        return false;
    }
    IDCompositionDesktopDevice* dcomp = g.DCompDevice();
    if (!dcomp ||
        FAILED(dcomp->CreateTargetForHwnd(m_overlayHwnd, TRUE, &m_dcompTarget)) ||
        FAILED(dcomp->CreateVisual(&m_dcompVisual)) ||
        FAILED(m_dcompVisual->SetContent(m_swapChain.Get())) ||
        FAILED(m_dcompTarget->SetRoot(m_dcompVisual.Get())) ||
        FAILED(dcomp->Commit())) {
        return false;
    }
    return true;
}

void ControlCenterModule::ReleaseRenderResources() {
    if (m_d2dContext) {
        m_d2dContext->SetTarget(nullptr);
    }
    m_targetBitmap.Reset();
    m_dcompVisual.Reset();
    m_dcompTarget.Reset();
    m_swapChain.Reset();
    m_d2dContext.Reset();
}

bool ControlCenterModule::BindBackBuffer() {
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

bool ControlCenterModule::CreateTextFormats() {
    if (!m_ctx) {
        return false;
    }
    IDWriteFactory* dw = m_ctx->Graphics().DWriteFactory();
    if (!dw) {
        return false;
    }
    auto makeFmt = [&](float size, DWRITE_FONT_WEIGHT w, Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) -> bool {
        if (FAILED(dw->CreateTextFormat(L"Segoe UI Variable", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                        DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &out))) {
            if (FAILED(dw->CreateTextFormat(L"Microsoft YaHei UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                            DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &out))) {
                return false;
            }
        }
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
        if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(out.Get(), &ellipsis))) {
            out->SetTrimming(&trim, ellipsis.Get());
        }
        return true;
    };
    bool ok = makeFmt(13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, m_titleFmt) &&
              makeFmt(12.2f, DWRITE_FONT_WEIGHT_MEDIUM, m_labelFmt) &&
              makeFmt(11.3f, DWRITE_FONT_WEIGHT_NORMAL, m_subFmt);
    if (ok) {
        if (FAILED(dw->CreateTextFormat(L"Segoe Fluent Icons", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                        15.0f, L"", &m_fluentFmt))) {
            dw->CreateTextFormat(L"Segoe MDL2 Assets", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                 DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                 15.0f, L"", &m_fluentFmt);
        }
        if (m_fluentFmt) {
            m_fluentFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_fluentFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    return ok;
}

void ControlCenterModule::SyncWindowBounds(float slideOffsetDip) {
    if (!m_overlayHwnd) {
        return;
    }
    int y = m_baseY + static_cast<int>(std::lround(slideOffsetDip * m_dpiScale));
    SetWindowPos(m_overlayHwnd, HWND_TOPMOST, m_baseX, y, m_widthPx, m_heightPx, SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

void ControlCenterModule::OnFullscreenChanged(bool isFullscreen) {
    if (isFullscreen && m_isOpen) {
        DestroyPanelNow();
    }
}

void ControlCenterModule::OnThemeChanged(bool isLightTheme) {
    m_isLightTheme = isLightTheme;
    if (m_isOpen && m_ctx) {
        m_ctx->RequestFrame();
    }
}

void ControlCenterModule::OnThemePresetChanged(const std::string&) {
    if (m_isOpen && m_ctx) {
        m_isLightTheme = m_ctx->CurrentThemePalette().isLight;
        m_ctx->RequestFrame();
    }
}

void ControlCenterModule::OnDisplayChanged() {
    if (m_isOpen && m_overlayHwnd && m_ctx) {
        m_ctx->ApplyCaptureAffinity(m_overlayHwnd);
        m_ctx->RequestFrame();
    }
}

void ControlCenterModule::OnDeviceLost() {
    if (m_isOpen) {
        ReleaseRenderResources();
    }
}

void ControlCenterModule::OnDeviceRestored() {
    if (m_isOpen && CreateRenderResources() && m_ctx) {
        m_ctx->RequestFrame();
    }
}

bool ControlCenterModule::OnRenderFrame(float dt) {
    if (!m_isOpen || !m_d2dContext || !m_swapChain || !m_ctx) {
        return false;
    }

    bool animating = m_openProgress.Step(dt, 460.0f, 36.0f);
    float progress = std::clamp(m_openProgress.value, 0.0f, 1.0f);

    if (m_closing && (!animating || progress <= 0.06f)) {
        DestroyPanelNow();
        return false;
    }

    m_d2dContext->BeginDraw();
    m_d2dContext->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, (1.0f - progress) * 12.0f));
    m_d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    DrawPanel(m_d2dContext.Get(), progress);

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

void ControlCenterModule::DrawPanel(ID2D1DeviceContext* dc, float alpha) {
    using Microsoft::WRL::ComPtr;
    const ThemePalette pal = m_ctx->CurrentThemePalette();
    auto withAlpha = [alpha](D2D1_COLOR_F c, float mul = 1.0f) {
        c.a = std::clamp(c.a * mul * alpha, 0.0f, 1.0f);
        return c;
    };

    dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    D2D1_RECT_F full = D2D1::RectF(0.0f, 0.0f, kPanelW, kPanelH);
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(full, kCornerRadius, kCornerRadius);

    GlassBackdrop::DrawLiquidGlassSurface(
        dc, m_ctx->Graphics().D2DFactory(),
        m_ctx->Graphics().BlurredWallpaper(), m_ctx->Graphics().WallpaperMonitorRect(),
        full, kCornerRadius, static_cast<float>(m_baseX), static_cast<float>(m_baseY),
        m_dpiScale, alpha, pal.isLight, false);

    ComPtr<ID2D1SolidColorBrush> veilBrush, outerRimBrush, innerHiBrush, fgBrush, subBrush, mutedBrush;
    ComPtr<ID2D1SolidColorBrush> cardBrush, cardBorderBrush, hoverBrush, accentBrush, accentSoftBrush;
    ComPtr<ID2D1SolidColorBrush> trackBrush, fillBrush, whiteBrush, offDiscBrush;

    dc->CreateSolidColorBrush(withAlpha(pal.surfaceFill, pal.isClearGlass ? 1.45f : 1.05f), &veilBrush);
    dc->CreateSolidColorBrush(withAlpha(pal.outerStroke), &outerRimBrush);
    dc->CreateSolidColorBrush(withAlpha(pal.innerHighlightTop, 0.75f), &innerHiBrush);
    dc->CreateSolidColorBrush(withAlpha(pal.textPrimary), &fgBrush);
    dc->CreateSolidColorBrush(withAlpha(pal.textSecondary), &subBrush);
    dc->CreateSolidColorBrush(withAlpha(pal.textSecondary, 0.55f), &mutedBrush);
    dc->CreateSolidColorBrush(withAlpha(pal.subPillFill), &cardBrush);
    dc->CreateSolidColorBrush(withAlpha(pal.subPillStroke), &cardBorderBrush);
    dc->CreateSolidColorBrush(withAlpha(pal.hoverFill), &hoverBrush);
    dc->CreateSolidColorBrush(withAlpha(pal.accent), &accentBrush);
    dc->CreateSolidColorBrush(withAlpha(pal.accent, 0.22f), &accentSoftBrush);
    dc->CreateSolidColorBrush(withAlpha(pal.isLight ? D2D1::ColorF(0.10f, 0.12f, 0.16f, 0.14f) : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.32f)), &trackBrush);
    dc->CreateSolidColorBrush(withAlpha(pal.accent), &fillBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f * alpha), &whiteBrush);
    dc->CreateSolidColorBrush(withAlpha(pal.hoverFill, 1.25f), &offDiscBrush);

    dc->FillRoundedRectangle(rr, veilBrush.Get());
    dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, kPanelW - 0.5f, kPanelH - 0.5f), kCornerRadius - 0.5f, kCornerRadius - 0.5f), outerRimBrush.Get(), 1.0f);
    dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(1.5f, 1.5f, kPanelW - 1.5f, kPanelH - 1.5f), kCornerRadius - 1.5f, kCornerRadius - 1.5f), innerHiBrush.Get(), 0.75f);

    auto drawCard = [&](const D2D1_RECT_F& r, bool hovered = false) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 14.0f, 14.0f), hovered ? hoverBrush.Get() : cardBrush.Get());
        dc->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(r.left + 0.5f, r.top + 0.5f, r.right - 0.5f, r.bottom - 0.5f), 13.5f, 13.5f),
            cardBorderBrush.Get(), 0.8f);
    };

    // 1. Wi-Fi / 蓝牙双卡片
    auto drawTile = [&](const D2D1_RECT_F& r, const wchar_t* glyph, const wchar_t* title, const std::wstring& sub, bool active) {
        drawCard(r, PtInRectF(r, m_mouseDipX, m_mouseDipY));
        const float cx = r.left + 28.0f;
        const float cy = (r.top + r.bottom) * 0.5f;
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 16.0f, 16.0f),
                        active ? accentBrush.Get() : offDiscBrush.Get());
        if (m_fluentFmt) {
            dc->DrawTextW(glyph, 1, m_fluentFmt.Get(),
                          D2D1::RectF(cx - 14.0f, cy - 14.0f, cx + 14.0f, cy + 14.0f),
                          active ? whiteBrush.Get() : fgBrush.Get());
        }
        if (m_titleFmt) {
            dc->DrawTextW(title, static_cast<UINT32>(wcslen(title)), m_titleFmt.Get(),
                          D2D1::RectF(r.left + 52.0f, r.top + 10.0f, r.right - 8.0f, r.top + 32.0f), fgBrush.Get());
        }
        if (m_subFmt) {
            dc->DrawTextW(sub.c_str(), static_cast<UINT32>(sub.size()), m_subFmt.Get(),
                          D2D1::RectF(r.left + 52.0f, r.top + 32.0f, r.right - 8.0f, r.bottom - 8.0f), subBrush.Get());
        }
    };

    std::wstring netSub = L"未连接";
    const wchar_t* netGlyph = L"\uE701";
    bool netActive = false;
    if (m_wifi.connected) {
        netSub = m_wifi.ssid;
        netActive = true;
    } else if (m_wifi.ethernetConnected) {
        netSub = L"以太网已连接";
        netGlyph = L"\uE839";
        netActive = true;
    }
    drawTile(kWifiTile, netGlyph, m_wifi.ethernetConnected && !m_wifi.connected ? L"网络" : L"Wi-Fi", netSub, netActive);
    const std::wstring btSub = m_wifi.bluetoothSupported ? (m_wifi.bluetoothOn ? L"已开启（点击切换）" : L"已关闭（点击开启）") : L"打开系统设置";
    drawTile(kBtTile, L"\uE702", L"蓝牙", btSub, m_wifi.bluetoothOn);

    // 2. 电源性能模式（节能 / 平衡 / 高性能）
    drawCard(kPowerCard);
    if (m_labelFmt) {
        dc->DrawTextW(L"性能模式", 4, m_labelFmt.Get(),
                      D2D1::RectF(kPowerCard.left + 14.0f, kPowerCard.top, kPowerCard.left + 100.0f, kPowerCard.bottom),
                      fgBrush.Get());
    }
    static constexpr const wchar_t* kPowerLabels[3] = { L"节能", L"平衡", L"高性能" };
    for (int i = 0; i < 3; ++i) {
        const D2D1_RECT_F sr = GetPowerSegRect(i);
        const bool active = (m_powerMode == i);
        const bool hov = PtInRectF(sr, m_mouseDipX, m_mouseDipY);
        if (active || hov) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(sr, 9.0f, 9.0f),
                                     active ? accentBrush.Get() : hoverBrush.Get());
        }
        if (m_subFmt) {
            m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            dc->DrawTextW(kPowerLabels[i], static_cast<UINT32>(wcslen(kPowerLabels[i])), m_subFmt.Get(), sr,
                          active ? whiteBrush.Get() : fgBrush.Get());
            m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
    }

    // 3. 声音卡片（独立静音按钮 + 互不重叠滑块）
    auto& audio = m_ctx->Audio();
    auto& bright = m_ctx->Brightness();
    drawCard(kVolCard);
    if (m_labelFmt) {
        dc->DrawTextW(L"系统声音", 4, m_labelFmt.Get(),
                      D2D1::RectF(kVolCard.left + 14.0f, kVolCard.top + 8.0f, kVolCard.left + 180.0f, kVolCard.top + 26.0f),
                      fgBrush.Get());
    }
    const bool muteHov = PtInRectF(kMuteBtn, m_mouseDipX, m_mouseDipY);
    dc->FillRoundedRectangle(D2D1::RoundedRect(kMuteBtn, 10.0f, 10.0f),
                             audio.IsMuted() ? accentSoftBrush.Get() : (muteHov ? hoverBrush.Get() : trackBrush.Get()));
    if (m_fluentFmt) {
        dc->DrawTextW(audio.IsMuted() ? L"\uE74F" : L"\uE995", 1, m_fluentFmt.Get(), kMuteBtn,
                      audio.IsMuted() ? accentBrush.Get() : fgBrush.Get());
    }

    auto drawSliderBar = [&](const D2D1_RECT_F& r, float ratio, bool enabled, const wchar_t* pctText) {
        const float cy = (r.top + r.bottom) * 0.5f;
        const float trTop = cy - 4.0f;
        const float trBot = cy + 4.0f;
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left, trTop, r.right, trBot), 4.0f, 4.0f), trackBrush.Get());
        const float clamped = enabled ? std::clamp(ratio, 0.0f, 1.0f) : 0.0f;
        const float fx = r.left + clamped * (r.right - r.left);
        if (enabled && fx > r.left + 2.0f) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left, trTop, fx, trBot), 4.0f, 4.0f), fillBrush.Get());
        }
        if (enabled) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(fx, cy), 7.5f, 7.5f), whiteBrush.Get());
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(fx, cy), 7.5f, 7.5f), outerRimBrush.Get(), 0.7f);
        }
        if (m_subFmt) {
            m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            dc->DrawTextW(pctText, static_cast<UINT32>(wcslen(pctText)), m_subFmt.Get(),
                          D2D1::RectF(r.right + 4.0f, r.top, kPanelW - 24.0f, r.bottom),
                          enabled ? fgBrush.Get() : mutedBrush.Get());
            m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
    };

    wchar_t volPct[16]{};
    swprintf_s(volPct, L"%d%%", static_cast<int>(std::lround(audio.Volume() * 100.0f)));
    drawSliderBar(kVolSlider, audio.IsMuted() ? 0.0f : audio.Volume(), !audio.IsMuted(), volPct);

    // 4. 多屏联动亮度卡片
    drawCard(kBrightCard);
    const bool brightOk = bright.IsSupported();
    const auto displays = bright.Displays();
    std::wstring brTitle = L"显示器亮度";
    if (!brightOk) {
        brTitle += L" · 当前屏不支持调光";
    } else if (displays.size() > 1) {
        brTitle += L"（联动 " + std::to_wstring(displays.size()) + L" 块屏幕）";
    }
    if (m_labelFmt) {
        dc->DrawTextW(brTitle.c_str(), static_cast<UINT32>(brTitle.size()), m_labelFmt.Get(),
                      D2D1::RectF(kBrightCard.left + 14.0f, kBrightCard.top + 8.0f, kBrightCard.right - 14.0f, kBrightCard.top + 26.0f),
                      brightOk ? fgBrush.Get() : mutedBrush.Get());
    }
    wchar_t brPct[16]{};
    swprintf_s(brPct, L"%d%%", bright.BrightnessPercent());
    drawSliderBar(kBrightSlider, static_cast<float>(bright.BrightnessPercent()) / 100.0f, brightOk, brightOk ? brPct : L"--");

    // 5. 底部三合一面板（音频输出设备 / 应用独立混音器 / 可用 Wi-Fi 列表）
    drawCard(kBottomCard);
    static constexpr const wchar_t* kTabNames[3] = { L"音频输出", L"应用混音", L"Wi-Fi 列表" };
    for (int t = 0; t < 3; ++t) {
        const D2D1_RECT_F tr = GetBottomTabRect(t);
        const bool active = (m_bottomTab == t);
        const bool hov = PtInRectF(tr, m_mouseDipX, m_mouseDipY);
        if (active || hov) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(tr, 9.0f, 9.0f),
                                     active ? accentSoftBrush.Get() : hoverBrush.Get());
        }
        if (m_subFmt) {
            m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            dc->DrawTextW(kTabNames[t], static_cast<UINT32>(wcslen(kTabNames[t])), m_subFmt.Get(), tr,
                          active ? accentBrush.Get() : subBrush.Get());
            m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
    }

    if (m_bottomTab == 0) {
        const auto& devices = audio.Devices();
        const int maxScroll = std::max(0, static_cast<int>(devices.size()) - kMaxListVisible);
        m_listScroll = std::clamp(m_listScroll, 0, maxScroll);
        for (int row = 0; row < kMaxListVisible; ++row) {
            const size_t idx = static_cast<size_t>(m_listScroll + row);
            if (idx >= devices.size()) break;
            const D2D1_RECT_F r = GetListRowRect(row);
            const bool hov = PtInRectF(r, m_mouseDipX, m_mouseDipY);
            const bool isDef = devices[idx].isDefault;
            if (isDef || hov) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(r, 9.0f, 9.0f),
                                         isDef ? accentSoftBrush.Get() : hoverBrush.Get());
            }
            if (m_subFmt) {
                dc->DrawTextW(devices[idx].name.c_str(), static_cast<UINT32>(devices[idx].name.size()),
                              m_subFmt.Get(), D2D1::RectF(r.left + 12.0f, r.top, r.right - 30.0f, r.bottom),
                              isDef ? fgBrush.Get() : subBrush.Get());
            }
            if (isDef && m_fluentFmt) {
                dc->DrawTextW(L"\uE73E", 1, m_fluentFmt.Get(),
                              D2D1::RectF(r.right - 26.0f, r.top, r.right - 6.0f, r.bottom), accentBrush.Get());
            }
        }
    } else if (m_bottomTab == 1) {
        const auto& sessions = audio.AppSessions();
        if (sessions.empty() && m_subFmt) {
            m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            dc->DrawTextW(L"当前没有发声的应用会话", 11, m_subFmt.Get(),
                          D2D1::RectF(kBottomCard.left, kListTopY + 30.0f, kBottomCard.right, kListTopY + 60.0f),
                          mutedBrush.Get());
            m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        } else {
            const int maxScroll = std::max(0, static_cast<int>(sessions.size()) - kMaxListVisible);
            m_listScroll = std::clamp(m_listScroll, 0, maxScroll);
            for (int row = 0; row < kMaxListVisible; ++row) {
                const size_t idx = static_cast<size_t>(m_listScroll + row);
                if (idx >= sessions.size()) break;
                const auto& s = sessions[idx];
                const D2D1_RECT_F r = GetListRowRect(row);
                dc->FillRoundedRectangle(D2D1::RoundedRect(r, 9.0f, 9.0f), cardBrush.Get());
                if (m_subFmt) {
                    dc->DrawTextW(s.name.c_str(), static_cast<UINT32>(s.name.size()),
                                  m_subFmt.Get(), D2D1::RectF(r.left + 8.0f, r.top, r.left + 96.0f, r.bottom),
                                  fgBrush.Get());
                }
                const D2D1_RECT_F mr = GetMixerMuteRect(r);
                if (m_fluentFmt) {
                    dc->DrawTextW(s.muted ? L"\uE74F" : L"\uE995", 1, m_fluentFmt.Get(), mr,
                                  s.muted ? accentBrush.Get() : subBrush.Get());
                }
                const D2D1_RECT_F sr = GetMixerSliderRect(r);
                const float cy = (sr.top + sr.bottom) * 0.5f;
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(sr.left, cy - 3.0f, sr.right, cy + 3.0f), 3.0f, 3.0f), trackBrush.Get());
                const float fx = sr.left + (s.muted ? 0.0f : s.volume) * (sr.right - sr.left);
                if (!s.muted && fx > sr.left + 1.0f) {
                    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(sr.left, cy - 3.0f, fx, cy + 3.0f), 3.0f, 3.0f), fillBrush.Get());
                }
                wchar_t apct[16]{};
                swprintf_s(apct, L"%d%%", static_cast<int>(std::lround(s.volume * 100.0f)));
                if (m_subFmt) {
                    m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                    dc->DrawTextW(apct, static_cast<UINT32>(wcslen(apct)), m_subFmt.Get(),
                                  D2D1::RectF(sr.right + 2.0f, r.top, r.right - 6.0f, r.bottom), subBrush.Get());
                    m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                }
            }
        }
    } else {
        if (m_wifiList.empty() && m_subFmt) {
            m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            dc->DrawTextW(L"暂无可用 Wi-Fi（或仅使用有线网）", 17, m_subFmt.Get(),
                          D2D1::RectF(kBottomCard.left, kListTopY + 30.0f, kBottomCard.right, kListTopY + 60.0f),
                          mutedBrush.Get());
            m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        } else {
            const int maxScroll = std::max(0, static_cast<int>(m_wifiList.size()) - kMaxListVisible);
            m_listScroll = std::clamp(m_listScroll, 0, maxScroll);
            for (int row = 0; row < kMaxListVisible; ++row) {
                const size_t idx = static_cast<size_t>(m_listScroll + row);
                if (idx >= m_wifiList.size()) break;
                const auto& w = m_wifiList[idx];
                const D2D1_RECT_F r = GetListRowRect(row);
                const bool hov = PtInRectF(r, m_mouseDipX, m_mouseDipY);
                if (w.connected || hov) {
                    dc->FillRoundedRectangle(D2D1::RoundedRect(r, 9.0f, 9.0f),
                                             w.connected ? accentSoftBrush.Get() : hoverBrush.Get());
                }
                std::wstring line = w.ssid + (w.connected ? L" · 已连接" : (w.hasProfile ? L"" : L" · 需密码"));
                if (m_subFmt) {
                    dc->DrawTextW(line.c_str(), static_cast<UINT32>(line.size()), m_subFmt.Get(),
                                  D2D1::RectF(r.left + 12.0f, r.top, r.right - 52.0f, r.bottom),
                                  w.connected ? fgBrush.Get() : subBrush.Get());
                    wchar_t sig[16]{};
                    swprintf_s(sig, L"%d%%", w.signalQuality);
                    m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                    dc->DrawTextW(sig, static_cast<UINT32>(wcslen(sig)), m_subFmt.Get(),
                                  D2D1::RectF(r.right - 50.0f, r.top, r.right - 10.0f, r.bottom), subBrush.Get());
                    m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                }
            }
        }
    }
}

void ControlCenterModule::HandleSliderDrag(float dipX) {
    if (!m_ctx) return;
    if (m_draggingSlider == 1) {
        float ratio = std::clamp((dipX - kVolSlider.left) / (kVolSlider.right - kVolSlider.left), 0.0f, 1.0f);
        m_ctx->Audio().SetVolume(ratio);
        m_ctx->RequestFrame();
    } else if (m_draggingSlider == 2 && m_ctx->Brightness().IsSupported()) {
        float ratio = std::clamp((dipX - kBrightSlider.left) / (kBrightSlider.right - kBrightSlider.left), 0.0f, 1.0f);
        m_ctx->Brightness().SetBrightnessAsync(static_cast<int>(std::lround(ratio * 100.0f)));
        m_ctx->RequestFrame();
    } else if (m_draggingSlider >= 100 && m_draggingAppPid != 0) {
        const int row = m_draggingSlider - 100;
        const D2D1_RECT_F sr = GetMixerSliderRect(GetListRowRect(row));
        float ratio = std::clamp((dipX - sr.left) / std::max(1.0f, sr.right - sr.left), 0.0f, 1.0f);
        m_ctx->Audio().SetAppSessionVolume(m_draggingAppPid, ratio);
        m_ctx->RequestFrame();
    }
}

void ControlCenterModule::HandleClick(float dipX, float dipY) {
    if (!m_ctx) return;
    if (PtInRectF(kWifiTile, dipX, dipY)) {
        if (m_bottomTab != 2) {
            m_bottomTab = 2;
            m_listScroll = 0;
            RefreshNetworkAndPowerAsync();
            m_ctx->RequestFrame();
        } else {
            NetworkHelper::OpenWifiSettings();
            CloseAnimated();
        }
        return;
    }
    if (PtInRectF(kBtTile, dipX, dipY)) {
        if (m_wifi.bluetoothSupported) {
            auto st = m_asyncData;
            WorkerPool::Instance().Post([st]() {
                NetworkHelper::ToggleBluetoothRadio();
                if (!st || !st->alive.load(std::memory_order_acquire)) return;
                WifiStatusInfo wifi = NetworkHelper::QueryCurrentWifi();
                {
                    std::lock_guard<std::mutex> lock(st->mtx);
                    st->wifi = std::move(wifi);
                }
                if (st->notifyHwnd && IsWindow(st->notifyHwnd)) {
                    PostMessageW(st->notifyHwnd, kMsgAsyncStatusReady, 0, 0);
                }
            });
        } else {
            NetworkHelper::OpenBluetoothSettings();
            CloseAnimated();
        }
        return;
    }
    if (PtInRectF(kMuteBtn, dipX, dipY)) {
        m_ctx->Audio().ToggleMute();
        m_ctx->RequestFrame();
        return;
    }
    for (int i = 0; i < 3; ++i) {
        if (PtInRectF(GetPowerSegRect(i), dipX, dipY)) {
            m_powerMode = i;
            WorkerPool::Instance().Post([i]() { NetworkHelper::SetPowerOverlayMode(i); });
            m_ctx->RequestFrame();
            return;
        }
    }
    for (int t = 0; t < 3; ++t) {
        if (PtInRectF(GetBottomTabRect(t), dipX, dipY)) {
            if (m_bottomTab != t) {
                m_bottomTab = t;
                m_listScroll = 0;
                if (t == 0) m_ctx->Audio().RefreshDevices();
                else if (t == 1) m_ctx->Audio().RefreshAppSessions();
                else RefreshNetworkAndPowerAsync();
                m_ctx->RequestFrame();
            }
            return;
        }
    }

    if (m_bottomTab == 0) {
        const auto& devices = m_ctx->Audio().Devices();
        for (int row = 0; row < kMaxListVisible; ++row) {
            const size_t idx = static_cast<size_t>(m_listScroll + row);
            if (idx >= devices.size()) break;
            if (PtInRectF(GetListRowRect(row), dipX, dipY)) {
                m_ctx->Audio().SetDefaultOutputDevice(devices[idx].id);
                m_ctx->RequestFrame();
                return;
            }
        }
    } else if (m_bottomTab == 1) {
        const auto& sessions = m_ctx->Audio().AppSessions();
        for (int row = 0; row < kMaxListVisible; ++row) {
            const size_t idx = static_cast<size_t>(m_listScroll + row);
            if (idx >= sessions.size()) break;
            const D2D1_RECT_F r = GetListRowRect(row);
            if (PtInRectF(GetMixerMuteRect(r), dipX, dipY)) {
                m_ctx->Audio().ToggleAppSessionMute(sessions[idx].pid);
                m_ctx->RequestFrame();
                return;
            }
        }
    } else if (m_bottomTab == 2) {
        for (int row = 0; row < kMaxListVisible; ++row) {
            const size_t idx = static_cast<size_t>(m_listScroll + row);
            if (idx >= m_wifiList.size()) break;
            if (PtInRectF(GetListRowRect(row), dipX, dipY)) {
                const auto item = m_wifiList[idx];
                if (item.connected) {
                    WorkerPool::Instance().Post([]() { NetworkHelper::DisconnectWifi(); });
                } else if (item.hasProfile) {
                    const std::wstring ssid = item.ssid;
                    WorkerPool::Instance().Post([ssid]() { NetworkHelper::ConnectSavedWifi(ssid); });
                } else {
                    NetworkHelper::OpenWifiSettings();
                    CloseAnimated();
                    return;
                }
                RefreshNetworkAndPowerAsync();
                return;
            }
        }
    }
}

LRESULT CALLBACK ControlCenterModule::OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    ControlCenterModule* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<ControlCenterModule*>(cs->lpCreateParams);
        if (self) {
            self->m_overlayHwnd = hwnd;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<ControlCenterModule*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT ControlCenterModule::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_DPICHANGED: {
        const UINT newDpi = HIWORD(wParam);
        if (newDpi >= 72) {
            m_dpiScale = static_cast<float>(newDpi) / 96.0f;
            m_widthPx = static_cast<int>(std::lround(kPanelW * m_dpiScale));
            m_heightPx = static_cast<int>(std::lround(kPanelH * m_dpiScale));
            if (const auto* suggested = reinterpret_cast<const RECT*>(lParam)) {
                m_baseX = suggested->left;
                m_baseY = suggested->top;
            }
            ReleaseRenderResources();
            if (CreateRenderResources()) {
                SyncWindowBounds(0.0f);
                if (m_ctx) m_ctx->RequestFrame();
            }
        }
        return 0;
    }

    case kMsgAsyncStatusReady:
        if (m_asyncData) {
            std::lock_guard<std::mutex> lock(m_asyncData->mtx);
            m_wifi = m_asyncData->wifi;
            m_wifiList = m_asyncData->wifiList;
            m_powerMode = m_asyncData->powerMode;
        }
        if (m_ctx) m_ctx->RequestFrame();
        return 0;

    case WM_LBUTTONDOWN: {
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        // 静音键统一在 WM_LBUTTONUP -> HandleClick 触发，彻底消除按下+松手双击自抵消 Bug
        if (PtInRectF(kVolSlider, dipX, dipY)) {
            m_draggingSlider = 1;
            SetCapture(m_overlayHwnd);
            HandleSliderDrag(dipX);
            return 0;
        }
        if (PtInRectF(kBrightSlider, dipX, dipY) && m_ctx && m_ctx->Brightness().IsSupported()) {
            m_draggingSlider = 2;
            SetCapture(m_overlayHwnd);
            HandleSliderDrag(dipX);
            return 0;
        }
        if (m_bottomTab == 1 && m_ctx) {
            const auto& sessions = m_ctx->Audio().AppSessions();
            for (int row = 0; row < kMaxListVisible; ++row) {
                const size_t idx = static_cast<size_t>(m_listScroll + row);
                if (idx >= sessions.size()) break;
                const D2D1_RECT_F sr = GetMixerSliderRect(GetListRowRect(row));
                if (PtInRectF(sr, dipX, dipY)) {
                    m_draggingSlider = 100 + row;
                    m_draggingAppPid = sessions[idx].pid;
                    SetCapture(m_overlayHwnd);
                    HandleSliderDrag(dipX);
                    return 0;
                }
            }
        }
        return 0;
    }

    case WM_MOUSEMOVE: {
        m_mouseDipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        m_mouseDipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        if (m_draggingSlider != 0) {
            HandleSliderDrag(m_mouseDipX);
        } else if (m_ctx) {
            m_ctx->RequestFrame();
        }
        return 0;
    }

    case WM_LBUTTONUP: {
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        if (m_draggingSlider != 0) {
            m_draggingSlider = 0;
            m_draggingAppPid = 0;
            ReleaseCapture();
            return 0;
        }
        HandleClick(dipX, dipY);
        return 0;
    }

    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        m_listScroll = std::max(0, m_listScroll + (delta > 0 ? -1 : 1));
        if (m_ctx) m_ctx->RequestFrame();
        return 0;
    }

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            CloseAnimated();
            return 0;
        }
        break;

    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE) {
            CloseAnimated();
        }
        return 0;

    case WM_CAPTURECHANGED:
    case WM_CANCELMODE:
        m_draggingSlider = 0;
        m_draggingAppPid = 0;
        return 0;

    case WM_KILLFOCUS:
    case WM_CLOSE:
        CloseAnimated();
        return 0;

    default:
        break;
    }
    return DefWindowProcW(m_overlayHwnd, msg, wParam, lParam);
}

} // namespace lg
