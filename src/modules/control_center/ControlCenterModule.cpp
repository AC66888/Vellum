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

constexpr D2D1_RECT_F kWifiTile = { 16.0f, 16.0f, 164.0f, 76.0f };
constexpr D2D1_RECT_F kBtTile = { 176.0f, 16.0f, 324.0f, 76.0f };
constexpr D2D1_RECT_F kMuteBtn = { 16.0f, 114.0f, 44.0f, 142.0f };
constexpr D2D1_RECT_F kVolSlider = { 52.0f, 114.0f, 282.0f, 142.0f };
constexpr D2D1_RECT_F kBrightSlider = { 52.0f, 184.0f, 282.0f, 212.0f };

} // namespace

ControlCenterModule::~ControlCenterModule() {
    Shutdown();
}

bool ControlCenterModule::Init(AppContext& ctx) {
    m_ctx = &ctx;
    m_isLightTheme = ctx.IsLightTheme();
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
        m_closing = false;
        m_openProgress.target = 1.0f;
        SetForegroundWindow(m_overlayHwnd);
        m_ctx->RequestFrame();
        return true;
    }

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
        if (FAILED(dw->CreateTextFormat(L"Segoe UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                        DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &out))) {
            return false;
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
    return makeFmt(14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, m_titleFmt) &&
           makeFmt(13.0f, DWRITE_FONT_WEIGHT_MEDIUM, m_labelFmt) &&
           makeFmt(11.5f, DWRITE_FONT_WEIGHT_NORMAL, m_subFmt);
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
    D2D1_RECT_F full = D2D1::RectF(0.0f, 0.0f, kPanelW, kPanelH);
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(full, kCornerRadius, kCornerRadius);

    // 1. GPU 硬件液态玻璃基底 + 1px 渐变高光描边（无 Win11 Acrylic 黑白块/卡顿）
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
        m_isLightTheme,
        false);

    D2D1_GRADIENT_STOP borderStops[3]{
        { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, (m_isLightTheme ? 0.72f : 0.55f) * alpha) },
        { 0.5f, D2D1::ColorF(1.0f, 1.0f, 1.0f, (m_isLightTheme ? 0.25f : 0.15f) * alpha) },
        { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, (m_isLightTheme ? 0.45f : 0.30f) * alpha) }
    };
    ComPtr<ID2D1GradientStopCollection> borderCol;
    if (SUCCEEDED(dc->CreateGradientStopCollection(borderStops, 3, &borderCol))) {
        ComPtr<ID2D1LinearGradientBrush> borderBrush;
        if (SUCCEEDED(dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(0.0f, kPanelH)),
                borderCol.Get(),
                &borderBrush))) {
            dc->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, kPanelW - 0.5f, kPanelH - 0.5f), kCornerRadius - 0.5f, kCornerRadius - 0.5f),
                borderBrush.Get(),
                1.0f);
        }
    }

    D2D1_COLOR_F fgCol = m_isLightTheme ? D2D1::ColorF(0.08f, 0.10f, 0.14f, 0.95f * alpha)
                                        : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.95f * alpha);
    D2D1_COLOR_F subCol = m_isLightTheme ? D2D1::ColorF(0.20f, 0.26f, 0.36f, 0.72f * alpha)
                                         : D2D1::ColorF(0.80f, 0.87f, 0.96f, 0.68f * alpha);
    D2D1_COLOR_F accentCol = D2D1::ColorF(0.32f, 0.68f, 1.0f, 0.92f * alpha);

    ComPtr<ID2D1SolidColorBrush> fgBrush, subBrush, cardBrush, hoverBrush, accentBrush, trackBrush, dimBrush;
    dc->CreateSolidColorBrush(fgCol, &fgBrush);
    dc->CreateSolidColorBrush(subCol, &subBrush);
    dc->CreateSolidColorBrush(
        m_isLightTheme ? D2D1::ColorF(0.10f, 0.16f, 0.28f, 0.08f * alpha) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f * alpha),
        &cardBrush);
    dc->CreateSolidColorBrush(
        m_isLightTheme ? D2D1::ColorF(0.10f, 0.16f, 0.28f, 0.15f * alpha) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.17f * alpha),
        &hoverBrush);
    dc->CreateSolidColorBrush(accentCol, &accentBrush);
    dc->CreateSolidColorBrush(
        m_isLightTheme ? D2D1::ColorF(0.10f, 0.16f, 0.28f, 0.16f * alpha) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f * alpha),
        &trackBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.55f, 0.58f, 0.64f, 0.45f * alpha), &dimBrush);

    // 2. 顶部 Wi-Fi 与蓝牙快捷磁贴
    auto drawTile = [&](const D2D1_RECT_F& r, const wchar_t* title, const std::wstring& sub, bool active) {
        bool hov = PtInRectF(r, m_mouseDipX, m_mouseDipY);
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 14.0f, 14.0f), hov ? hoverBrush.Get() : cardBrush.Get());
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(r.left + 22.0f, (r.top + r.bottom) * 0.5f), 11.0f, 11.0f),
                        active ? accentBrush.Get() : trackBrush.Get());
        if (m_titleFmt && fgBrush) {
            dc->DrawTextW(title, static_cast<UINT32>(wcslen(title)), m_titleFmt.Get(),
                          D2D1::RectF(r.left + 40.0f, r.top + 10.0f, r.right - 8.0f, r.top + 32.0f), fgBrush.Get());
        }
        if (m_subFmt && subBrush) {
            dc->DrawTextW(sub.c_str(), static_cast<UINT32>(sub.size()), m_subFmt.Get(),
                          D2D1::RectF(r.left + 40.0f, r.top + 32.0f, r.right - 8.0f, r.bottom - 8.0f), subBrush.Get());
        }
    };

    std::wstring wifiSub = m_wifi.connected ? m_wifi.ssid : (m_wifi.hasAdapter ? L"未连接" : L"网络设置");
    drawTile(kWifiTile, L"Wi-Fi", wifiSub, m_wifi.connected);
    drawTile(kBtTile, L"蓝牙", L"打开设置", false);

    // 3. 主音量滑块
    if (m_labelFmt && fgBrush) {
        dc->DrawTextW(L"声音", 2, m_labelFmt.Get(), D2D1::RectF(18.0f, 88.0f, 120.0f, 110.0f), fgBrush.Get());
    }
    dc->FillRoundedRectangle(D2D1::RoundedRect(kMuteBtn, 10.0f, 10.0f),
                             PtInRectF(kMuteBtn, m_mouseDipX, m_mouseDipY) ? hoverBrush.Get() : cardBrush.Get());
    if (m_subFmt && fgBrush) {
        const wchar_t* muteTxt = m_audio.IsMuted() ? L"静" : L"音";
        dc->DrawTextW(muteTxt, 1, m_subFmt.Get(),
                      D2D1::RectF(kMuteBtn.left + 8.0f, kMuteBtn.top, kMuteBtn.right, kMuteBtn.bottom),
                      m_audio.IsMuted() ? dimBrush.Get() : fgBrush.Get());
    }

    auto drawSlider = [&](const D2D1_RECT_F& r, float ratio, bool enabled, const wchar_t* pctText) {
        float cy = (r.top + r.bottom) * 0.5f;
        D2D1_RECT_F track = D2D1::RectF(r.left, cy - 4.0f, r.right, cy + 4.0f);
        dc->FillRoundedRectangle(D2D1::RoundedRect(track, 4.0f, 4.0f), trackBrush.Get());
        float fillRight = r.left + std::clamp(ratio, 0.0f, 1.0f) * (r.right - r.left);
        D2D1_RECT_F fill = D2D1::RectF(r.left, cy - 4.0f, std::max(fillRight, r.left + 8.0f), cy + 4.0f);
        dc->FillRoundedRectangle(D2D1::RoundedRect(fill, 4.0f, 4.0f), enabled ? accentBrush.Get() : dimBrush.Get());
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(fillRight, cy), 7.5f, 7.5f),
                        enabled ? fgBrush.Get() : dimBrush.Get());
        if (m_subFmt) {
            dc->DrawTextW(pctText, static_cast<UINT32>(wcslen(pctText)), m_subFmt.Get(),
                          D2D1::RectF(r.right + 10.0f, r.top, kPanelW - 14.0f, r.bottom),
                          enabled ? fgBrush.Get() : subBrush.Get());
        }
    };

    wchar_t volPct[16]{};
    swprintf_s(volPct, L"%d%%", static_cast<int>(std::lround(m_audio.Volume() * 100.0f)));
    drawSlider(kVolSlider, m_audio.IsMuted() ? 0.0f : m_audio.Volume(), !m_audio.IsMuted(), volPct);

    // 4. 屏幕亮度滑块（异步 DDC/CI，不支持时优雅置灰）
    bool brightOk = m_brightness.IsSupported();
    if (m_labelFmt) {
        const wchar_t* bTitle = brightOk ? L"亮度" : L"亮度（当前显示器不支持调光）";
        dc->DrawTextW(bTitle, static_cast<UINT32>(wcslen(bTitle)), m_labelFmt.Get(),
                      D2D1::RectF(18.0f, 158.0f, kPanelW - 16.0f, 180.0f),
                      brightOk ? fgBrush.Get() : subBrush.Get());
    }
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(16.0f, 184.0f, 44.0f, 212.0f), 10.0f, 10.0f), cardBrush.Get());
    if (m_subFmt) {
        dc->DrawTextW(L"亮", 1, m_subFmt.Get(), D2D1::RectF(24.0f, 184.0f, 44.0f, 212.0f),
                      brightOk ? fgBrush.Get() : dimBrush.Get());
    }
    wchar_t brPct[16]{};
    swprintf_s(brPct, L"%d%%", m_brightness.BrightnessPercent());
    drawSlider(kBrightSlider, static_cast<float>(m_brightness.BrightnessPercent()) / 100.0f, brightOk, brightOk ? brPct : L"--");

    // 5. 音频输出设备一键切换列表
    if (m_labelFmt && fgBrush) {
        dc->DrawTextW(L"音频输出设备", 6, m_labelFmt.Get(), D2D1::RectF(18.0f, 226.0f, 200.0f, 248.0f), fgBrush.Get());
    }

    const auto& devices = m_audio.Devices();
    constexpr int kMaxVisible = 4;
    constexpr float kRowH = 32.0f;
    int maxScroll = std::max(0, static_cast<int>(devices.size()) - kMaxVisible);
    m_deviceScroll = std::clamp(m_deviceScroll, 0, maxScroll);

    for (int row = 0; row < kMaxVisible; ++row) {
        size_t idx = static_cast<size_t>(m_deviceScroll + row);
        if (idx >= devices.size()) {
            break;
        }
        float y = 252.0f + row * (kRowH + 4.0f);
        D2D1_RECT_F r = D2D1::RectF(16.0f, y, kPanelW - 16.0f, y + kRowH);
        bool hov = PtInRectF(r, m_mouseDipX, m_mouseDipY);
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 10.0f, 10.0f),
                                 (devices[idx].isDefault || hov) ? hoverBrush.Get() : cardBrush.Get());
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(r.left + 14.0f, (r.top + r.bottom) * 0.5f), 4.0f, 4.0f),
                        devices[idx].isDefault ? accentBrush.Get() : trackBrush.Get());
        if (m_subFmt) {
            dc->DrawTextW(devices[idx].name.c_str(), static_cast<UINT32>(devices[idx].name.size()),
                          m_subFmt.Get(), D2D1::RectF(r.left + 26.0f, r.top, r.right - 10.0f, r.bottom),
                          devices[idx].isDefault ? fgBrush.Get() : subBrush.Get());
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
    constexpr float kRowH = 32.0f;
    for (int row = 0; row < kMaxVisible; ++row) {
        size_t idx = static_cast<size_t>(m_deviceScroll + row);
        if (idx >= devices.size()) {
            break;
        }
        float y = 252.0f + row * (kRowH + 4.0f);
        D2D1_RECT_F r = D2D1::RectF(16.0f, y, kPanelW - 16.0f, y + kRowH);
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
