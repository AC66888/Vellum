#include "modules/control_center/ControlCenterModule.h"
#include "core/AppContext.h"
#include "core/GlassBackdrop.h"

#include <dwmapi.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace lg {

namespace {
constexpr wchar_t kCcOverlayClass[] = L"LiquidGlassControlCenterOverlay";
constexpr wchar_t kCcBackdropClass[] = L"LiquidGlassControlCenterBackdrop";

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

constexpr D2D1_RECT_F kWifiTile = { 16.0f, 16.0f, 172.0f, 82.0f };
constexpr D2D1_RECT_F kBtTile = { 184.0f, 16.0f, 340.0f, 82.0f };
constexpr D2D1_RECT_F kVolCard = { 16.0f, 94.0f, 340.0f, 168.0f };
constexpr D2D1_RECT_F kMuteBtn = { 28.0f, 128.0f, 56.0f, 156.0f };
constexpr D2D1_RECT_F kVolSlider = { 28.0f, 128.0f, 286.0f, 156.0f };
constexpr D2D1_RECT_F kBrightCard = { 16.0f, 180.0f, 340.0f, 254.0f };
constexpr D2D1_RECT_F kBrightIcon = { 28.0f, 214.0f, 56.0f, 242.0f };
constexpr D2D1_RECT_F kBrightSlider = { 28.0f, 214.0f, 286.0f, 242.0f };
constexpr D2D1_RECT_F kDeviceCard = { 16.0f, 266.0f, 340.0f, 430.0f };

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
    m_openProgress.target = 0.0f;
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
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
        m_ctx->RequestFrame();
        return true;
    }

    m_ctx->NotifyTransientPopupOpened(this);
    m_isLightTheme = m_ctx->IsLightTheme();
    HINSTANCE hInst = m_ctx->Instance();

    WNDCLASSEXW wcOverlay{};
    wcOverlay.cbSize = sizeof(wcOverlay);
    wcOverlay.lpfnWndProc = &ControlCenterModule::OverlayWndProc;
    wcOverlay.hInstance = hInst;
    wcOverlay.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wcOverlay.lpszClassName = kCcOverlayClass;
    RegisterClassExW(&wcOverlay);

    WNDCLASSEXW wcBackdrop{};
    wcBackdrop.cbSize = sizeof(wcBackdrop);
    wcBackdrop.lpfnWndProc = &ControlCenterModule::BackdropWndProc;
    wcBackdrop.hInstance = hInst;
    wcBackdrop.lpszClassName = kCcBackdropClass;
    RegisterClassExW(&wcBackdrop);

    m_overlayHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kCcOverlayClass,
        L"LiquidGlassControlCenter",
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

    const COLORREF noBorder = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(m_overlayHwnd, DWMWA_BORDER_COLOR, &noBorder, sizeof(noBorder));
    const DWM_WINDOW_CORNER_PREFERENCE noRound = DWMWCP_DONOTROUND;
    DwmSetWindowAttribute(m_overlayHwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &noRound, sizeof(noRound));

    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);

    m_dpiScale = static_cast<float>(GetDpiForWindow(m_overlayHwnd)) / 96.0f;
    m_widthPx = static_cast<int>(std::lround(kPanelW * m_dpiScale));
    m_heightPx = static_cast<int>(std::lround(kPanelH * m_dpiScale));

    const int margin = static_cast<int>(std::lround(16.0f * m_dpiScale));
    const int bottomLift = static_cast<int>(std::lround(88.0f * m_dpiScale));
    m_baseX = mi.rcWork.right - m_widthPx - margin;
    m_baseY = mi.rcWork.bottom - m_heightPx - bottomLift;

    if (!CreateRenderResources() || !CreateTextFormats()) {
        DestroyPanelNow();
        return false;
    }

    // 仅在面板打开时初始化硬件控制器与网络查询
    m_audio.Initialize(m_overlayHwnd, kMsgAudioChanged);
    m_brightness.Initialize(m_overlayHwnd, kMsgBrightnessChanged);
    m_wifi = NetworkHelper::QueryCurrentWifi();

    m_isOpen = true;
    m_closing = false;
    m_deviceScroll = 0;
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
    m_audio.Shutdown();
    m_brightness.Shutdown();

    m_fluentFmt.Reset();
    m_subFmt.Reset();
    m_labelFmt.Reset();
    m_titleFmt.Reset();
    ReleaseRenderResources();

    if (m_overlayHwnd) {
        DestroyWindow(m_overlayHwnd);
        m_overlayHwnd = nullptr;
    }
    if (m_backdropHwnd) {
        DestroyWindow(m_backdropHwnd);
        m_backdropHwnd = nullptr;
    }

    bool wasOpen = m_isOpen;
    m_isOpen = false;
    m_closing = false;
    m_draggingSlider = 0;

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
    if (!g.CreateD2DDeviceContext(m_d2dContext)) {
        return false;
    }
    if (!g.CreateSwapChainForComposition(static_cast<UINT>(m_widthPx), static_cast<UINT>(m_heightPx), m_swapChain)) {
        return false;
    }
    if (!BindBackBuffer()) {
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
              makeFmt(12.5f, DWRITE_FONT_WEIGHT_MEDIUM, m_labelFmt) &&
              makeFmt(11.5f, DWRITE_FONT_WEIGHT_NORMAL, m_subFmt);
    if (ok) {
        if (FAILED(dw->CreateTextFormat(L"Segoe Fluent Icons", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                        15.5f, L"", &m_fluentFmt))) {
            dw->CreateTextFormat(L"Segoe MDL2 Assets", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                 DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                 15.5f, L"", &m_fluentFmt);
        }
        if (m_fluentFmt) {
            m_fluentFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_fluentFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    return ok;
}

void ControlCenterModule::ApplyBackdropAcrylic(bool /*isLightTheme*/) {
    GlassBackdrop::ApplyAcrylic(m_backdropHwnd, 0x0A000000u);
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
    if (m_isOpen) {
        ApplyBackdropAcrylic(isLightTheme);
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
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
        // 关闭动画完成 -> 彻底释放窗口、SwapChain 与硬件监听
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
    dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    D2D1_RECT_F full = D2D1::RectF(0.0f, 0.0f, kPanelW, kPanelH);
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(full, kCornerRadius, kCornerRadius);

    // 1. 三层暗色毛玻璃景深：L0 主底板 rgba(22,24,30,0.80) + 外圈深色压边 rgba(0,0,0,0.45) + 内圈顶部微高光 rgba(255,255,255,0.14)
    GlassBackdrop::DrawLiquidGlassSurface(
        dc,
        m_ctx->Graphics().D2DFactory(),
        m_ctx->Graphics().BlurredWallpaper(),
        m_ctx->Graphics().WallpaperMonitorRect(),
        full,
        kCornerRadius,
        static_cast<float>(m_baseX),
        static_cast<float>(m_baseY),
        m_dpiScale,
        alpha,
        false,
        false);

    ComPtr<ID2D1SolidColorBrush> veilBrush;
    dc->CreateSolidColorBrush(D2D1::ColorF(22.0f / 255.0f, 24.0f / 255.0f, 30.0f / 255.0f, 0.80f * alpha), &veilBrush);
    if (veilBrush) {
        dc->FillRoundedRectangle(rr, veilBrush.Get());
    }

    ComPtr<ID2D1SolidColorBrush> outerRimBrush;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.45f * alpha), &outerRimBrush);
    if (outerRimBrush) {
        dc->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, kPanelW - 0.5f, kPanelH - 0.5f), kCornerRadius - 0.5f, kCornerRadius - 0.5f),
            outerRimBrush.Get(), 1.0f);
    }

    D2D1_GRADIENT_STOP innerRimStops[3]{
        { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f * alpha) },
        { 0.35f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.05f * alpha) },
        { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.02f * alpha) }
    };
    ComPtr<ID2D1GradientStopCollection> innerRimCol;
    if (SUCCEEDED(dc->CreateGradientStopCollection(innerRimStops, 3, &innerRimCol))) {
        ComPtr<ID2D1LinearGradientBrush> innerRimBr;
        if (SUCCEEDED(dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(0.0f, kPanelH)),
                innerRimCol.Get(), &innerRimBr))) {
            dc->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(1.5f, 1.5f, kPanelW - 1.5f, kPanelH - 1.5f), kCornerRadius - 1.5f, kCornerRadius - 1.5f),
                innerRimBr.Get(), 1.0f);
        }
    }

    ComPtr<ID2D1SolidColorBrush> fgBrush, subBrush, mutedBrush, cardBrush, cardBorderBrush, hoverBrush;
    ComPtr<ID2D1SolidColorBrush> accentBrush, accentSoftBrush, pillTrackBrush, pillRimBrush, whiteBrush, darkIconBrush, offDiscBrush;
    dc->CreateSolidColorBrush(D2D1::ColorF(0xF5F7FA, 0.98f * alpha), &fgBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.68f * alpha), &subBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.45f * alpha), &mutedBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.055f * alpha), &cardBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.075f * alpha), &cardBorderBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.11f * alpha), &hoverBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0x0A84FF, 0.98f * alpha), &accentBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0x0A84FF, 0.20f * alpha), &accentSoftBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.30f * alpha), &pillTrackBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f * alpha), &pillRimBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f * alpha), &whiteBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0x1C1F26, 0.92f * alpha), &darkIconBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f * alpha), &offDiscBrush);

    auto drawBentoCard = [&](const D2D1_RECT_F& r, bool hovered = false) {
        D2D1_ROUNDED_RECT crr = D2D1::RoundedRect(r, 14.0f, 14.0f);
        dc->FillRoundedRectangle(crr, hovered ? hoverBrush.Get() : cardBrush.Get());
        dc->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(r.left + 0.5f, r.top + 0.5f, r.right - 0.5f, r.bottom - 0.5f), 13.5f, 13.5f),
            cardBorderBrush.Get(), 0.8f);
    };

    // 2. 顶部 Wi-Fi / 蓝牙双列 Bento 卡片（左侧 32px 圆形底盘 + 右侧粗体标题与实时副标题）
    auto drawTile = [&](const D2D1_RECT_F& r, const wchar_t* glyph, const wchar_t* title, const std::wstring& sub, bool active) {
        const bool hov = PtInRectF(r, m_mouseDipX, m_mouseDipY);
        drawBentoCard(r, hov);
        const float cx = r.left + 28.0f;
        const float cy = (r.top + r.bottom) * 0.5f;
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 16.0f, 16.0f),
                        active ? accentBrush.Get() : offDiscBrush.Get());
        if (m_fluentFmt && whiteBrush) {
            dc->DrawTextW(glyph, 1, m_fluentFmt.Get(),
                          D2D1::RectF(cx - 14.0f, cy - 14.0f, cx + 14.0f, cy + 14.0f),
                          active ? whiteBrush.Get() : fgBrush.Get());
        }
        if (m_titleFmt && fgBrush) {
            dc->DrawTextW(title, static_cast<UINT32>(wcslen(title)), m_titleFmt.Get(),
                          D2D1::RectF(r.left + 52.0f, r.top + 13.0f, r.right - 10.0f, r.top + 35.0f), fgBrush.Get());
        }
        if (m_subFmt && subBrush) {
            dc->DrawTextW(sub.c_str(), static_cast<UINT32>(sub.size()), m_subFmt.Get(),
                          D2D1::RectF(r.left + 52.0f, r.top + 35.0f, r.right - 10.0f, r.bottom - 10.0f), subBrush.Get());
        }
    };

    const std::wstring wifiSub = m_wifi.connected ? m_wifi.ssid : (m_wifi.hasAdapter ? L"未连接" : L"网络设置");
    drawTile(kWifiTile, L"\uE701", L"Wi-Fi", wifiSub, m_wifi.connected);
    drawTile(kBtTile, L"\uE702", L"蓝牙", L"打开设置", false);

    // macOS 同款 28px 高全圆角粗胶囊一体化滑块（深透轨道 + 纯白实心填充 + 矢量图标嵌于最左侧内部）
    auto drawPillSlider = [&](const D2D1_RECT_F& r, float ratio, bool enabled, const wchar_t* glyph, const wchar_t* pctText) {
        const float rad = (r.bottom - r.top) * 0.5f;
        const D2D1_ROUNDED_RECT trackRR = D2D1::RoundedRect(r, rad, rad);
        dc->FillRoundedRectangle(trackRR, pillTrackBrush.Get());

        const float clamped = std::clamp(ratio, 0.0f, 1.0f);
        const float trackW = r.right - r.left;
        const float fillW = enabled ? std::max(r.bottom - r.top, clamped * trackW) : 0.0f;

        if (fillW > 1.0f) {
            ComPtr<ID2D1RoundedRectangleGeometry> pillClip;
            if (ID2D1Factory1* fac = m_ctx->Graphics().D2DFactory();
                fac && SUCCEEDED(fac->CreateRoundedRectangleGeometry(trackRR, &pillClip))) {
                dc->PushLayer(D2D1::LayerParameters1(r, pillClip.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE), nullptr);
                D2D1_RECT_F fillR = D2D1::RectF(r.left, r.top, r.left + fillW, r.bottom);
                dc->FillRoundedRectangle(D2D1::RoundedRect(fillR, rad, rad), whiteBrush.Get());
                dc->PopLayer();
            }
        }
        dc->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(r.left + 0.5f, r.top + 0.5f, r.right - 0.5f, r.bottom - 0.5f), rad - 0.5f, rad - 0.5f),
            pillRimBrush.Get(), 0.75f);

        // 图标直接嵌在胶囊轨道最左侧内部
        const D2D1_RECT_F iconR = D2D1::RectF(r.left, r.top, r.left + (r.bottom - r.top), r.bottom);
        if (m_fluentFmt) {
            dc->DrawTextW(glyph, 1, m_fluentFmt.Get(), iconR,
                          (enabled && fillW >= (r.bottom - r.top)) ? darkIconBrush.Get() : mutedBrush.Get());
        }
        // 右侧等宽百分比
        if (m_subFmt) {
            m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            dc->DrawTextW(pctText, static_cast<UINT32>(wcslen(pctText)), m_subFmt.Get(),
                          D2D1::RectF(r.right + 6.0f, r.top, kPanelW - 24.0f, r.bottom),
                          enabled ? fgBrush.Get() : mutedBrush.Get());
            m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
    };

    // 3. 声音粗胶囊 Bento 卡片
    drawBentoCard(kVolCard);
    if (m_labelFmt && fgBrush) {
        dc->DrawTextW(L"声音", 2, m_labelFmt.Get(),
                      D2D1::RectF(kVolCard.left + 14.0f, kVolCard.top + 9.0f, kVolCard.left + 180.0f, kVolCard.top + 27.0f),
                      fgBrush.Get());
    }
    wchar_t volPct[16]{};
    swprintf_s(volPct, L"%d%%", static_cast<int>(std::lround(m_audio.Volume() * 100.0f)));
    drawPillSlider(kVolSlider, m_audio.IsMuted() ? 0.0f : m_audio.Volume(), !m_audio.IsMuted(),
                   m_audio.IsMuted() ? L"\uE74F" : L"\uE995", volPct);

    // 4. 亮度粗胶囊 Bento 卡片
    drawBentoCard(kBrightCard);
    const bool brightOk = m_brightness.IsSupported();
    if (m_labelFmt) {
        const wchar_t* bTitle = brightOk ? L"显示器亮度" : L"显示器亮度 · 不支持调光";
        dc->DrawTextW(bTitle, static_cast<UINT32>(wcslen(bTitle)), m_labelFmt.Get(),
                      D2D1::RectF(kBrightCard.left + 14.0f, kBrightCard.top + 9.0f, kBrightCard.right - 14.0f, kBrightCard.top + 27.0f),
                      brightOk ? fgBrush.Get() : mutedBrush.Get());
    }
    wchar_t brPct[16]{};
    swprintf_s(brPct, L"%d%%", m_brightness.BrightnessPercent());
    drawPillSlider(kBrightSlider, static_cast<float>(m_brightness.BrightnessPercent()) / 100.0f, brightOk,
                   L"\uE706", brightOk ? brPct : L"--");

    // 5. 底部音频输出设备列表（精致单行高亮态 + 选中对勾 \uE73E）
    drawBentoCard(kDeviceCard);
    if (m_labelFmt && fgBrush) {
        dc->DrawTextW(L"音频输出", 4, m_labelFmt.Get(),
                      D2D1::RectF(kDeviceCard.left + 14.0f, kDeviceCard.top + 9.0f, kDeviceCard.right - 14.0f, kDeviceCard.top + 27.0f),
                      fgBrush.Get());
    }

    const auto& devices = m_audio.Devices();
    constexpr int kMaxVisible = 4;
    constexpr float kRowH = 29.0f;
    const int maxScroll = std::max(0, static_cast<int>(devices.size()) - kMaxVisible);
    m_deviceScroll = std::clamp(m_deviceScroll, 0, maxScroll);

    for (int row = 0; row < kMaxVisible; ++row) {
        const size_t idx = static_cast<size_t>(m_deviceScroll + row);
        if (idx >= devices.size()) {
            break;
        }
        const float y = kDeviceCard.top + 32.0f + row * (kRowH + 3.0f);
        const D2D1_RECT_F r = D2D1::RectF(kDeviceCard.left + 10.0f, y, kDeviceCard.right - 10.0f, y + kRowH);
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
        if (isDef && m_fluentFmt && accentBrush) {
            dc->DrawTextW(L"\uE73E", 1, m_fluentFmt.Get(),
                          D2D1::RectF(r.right - 26.0f, r.top, r.right - 6.0f, r.bottom), accentBrush.Get());
        }
    }
}

void ControlCenterModule::HandleSliderDrag(float dipX) {
    if (m_draggingSlider == 1) {
        float ratio = std::clamp((dipX - kVolSlider.left) / (kVolSlider.right - kVolSlider.left), 0.0f, 1.0f);
        m_audio.SetVolume(ratio);
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
    } else if (m_draggingSlider == 2 && m_brightness.IsSupported()) {
        float ratio = std::clamp((dipX - kBrightSlider.left) / (kBrightSlider.right - kBrightSlider.left), 0.0f, 1.0f);
        m_brightness.SetBrightnessAsync(static_cast<int>(std::lround(ratio * 100.0f)));
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
    }
}

void ControlCenterModule::HandleClick(float dipX, float dipY) {
    if (PtInRectF(kWifiTile, dipX, dipY)) {
        NetworkHelper::OpenWifiSettings();
        CloseAnimated();
        return;
    }
    if (PtInRectF(kBtTile, dipX, dipY)) {
        NetworkHelper::OpenBluetoothSettings();
        CloseAnimated();
        return;
    }
    if (PtInRectF(kMuteBtn, dipX, dipY)) {
        m_audio.ToggleMute();
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
        return;
    }

    const auto& devices = m_audio.Devices();
    constexpr int kMaxVisible = 4;
    constexpr float kRowH = 29.0f;
    for (int row = 0; row < kMaxVisible; ++row) {
        size_t idx = static_cast<size_t>(m_deviceScroll + row);
        if (idx >= devices.size()) {
            break;
        }
        float y = kDeviceCard.top + 32.0f + row * (kRowH + 4.0f);
        D2D1_RECT_F r = D2D1::RectF(kDeviceCard.left + 10.0f, y, kDeviceCard.right - 10.0f, y + kRowH);
        if (PtInRectF(r, dipX, dipY)) {
            m_audio.SetDefaultOutputDevice(devices[idx].id);
            if (m_ctx) {
                m_ctx->RequestFrame();
            }
            return;
        }
    }
}

LRESULT CALLBACK ControlCenterModule::BackdropWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    return GlassBackdrop::HandleBackdropMessage(hwnd, msg, wParam, lParam);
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
    if (self) {
        return self->HandleMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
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
    case kMsgAudioChanged:
        m_audio.SyncFromEndpoint();
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
        return 0;

    case kMsgBrightnessChanged:
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
        return 0;

    case WM_LBUTTONDOWN: {
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        if (PtInRectF(kMuteBtn, dipX, dipY)) {
            m_audio.ToggleMute();
            if (m_ctx) m_ctx->RequestFrame();
            return 0;
        }
        if (PtInRectF(kVolSlider, dipX, dipY)) {
            m_draggingSlider = 1;
            SetCapture(m_overlayHwnd);
            HandleSliderDrag(dipX);
            return 0;
        }
        if (PtInRectF(kBrightSlider, dipX, dipY) && m_brightness.IsSupported()) {
            m_draggingSlider = 2;
            SetCapture(m_overlayHwnd);
            HandleSliderDrag(dipX);
            return 0;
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
            ReleaseCapture();
            return 0;
        }
        HandleClick(dipX, dipY);
        return 0;
    }

    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        m_deviceScroll = std::max(0, m_deviceScroll + (delta > 0 ? -1 : 1));
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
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
