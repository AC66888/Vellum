#include "modules/widgets/WidgetBase.h"
#include "core/AppContext.h"
#include "core/GlassBackdrop.h"

#include <dwmapi.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>

namespace lg {

namespace {
constexpr wchar_t kWidgetOverlayClass[] = L"LiquidGlassWidgetOverlay";
constexpr wchar_t kWidgetBackdropClass[] = L"LiquidGlassWidgetBackdrop";
constexpr UINT kMenuIdLockPos = 42001;
constexpr UINT kMenuIdHideWidget = 42002;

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
} // namespace

WidgetBase::WidgetBase(float widthDip, float heightDip, float cornerRadiusDip)
    : m_widthDip(widthDip)
    , m_heightDip(heightDip)
    , m_cornerRadiusDip(cornerRadiusDip) {}

WidgetBase::~WidgetBase() {
    Destroy();
}

bool WidgetBase::Create(AppContext& ctx, const WidgetConfig& cfg, POINT defaultPosPx, HostCallbacks callbacks) {
    m_ctx = &ctx;
    m_callbacks = std::move(callbacks);
    m_locked = cfg.locked;
    m_isLightTheme = ctx.IsLightTheme();

    HINSTANCE hInst = ctx.Instance();

    WNDCLASSEXW wcOverlay{};
    wcOverlay.cbSize = sizeof(wcOverlay);
    wcOverlay.lpfnWndProc = &WidgetBase::OverlayWndProc;
    wcOverlay.hInstance = hInst;
    wcOverlay.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wcOverlay.lpszClassName = kWidgetOverlayClass;
    RegisterClassExW(&wcOverlay);

    WNDCLASSEXW wcBackdrop{};
    wcBackdrop.cbSize = sizeof(wcBackdrop);
    wcBackdrop.lpfnWndProc = &WidgetBase::BackdropWndProc;
    wcBackdrop.hInstance = hInst;
    wcBackdrop.lpszClassName = kWidgetBackdropClass;
    RegisterClassExW(&wcBackdrop);

    // 单层 DirectComposition 渲染窗（零 GDI Acrylic 背板，彻底消除 Win11 直角灰块/黑白块）
    m_overlayHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kWidgetOverlayClass,
        L"LiquidGlassWidget",
        WS_POPUP,
        0, 0, 100, 100,
        nullptr,
        nullptr,
        hInst,
        this);
    if (!m_overlayHwnd) {
        Destroy();
        return false;
    }

    m_dpiScale = static_cast<float>(GetDpiForWindow(m_overlayHwnd)) / 96.0f;
    m_widthPx = std::max(static_cast<int>(std::lround(m_widthDip * m_dpiScale)), 1);
    m_heightPx = std::max(static_cast<int>(std::lround(m_heightDip * m_dpiScale)), 1);

    if (cfg.x >= 0 && cfg.y >= 0) {
        m_posX = cfg.x;
        m_posY = cfg.y;
    } else {
        m_posX = defaultPosPx.x;
        m_posY = defaultPosPx.y;
    }

    // 确保位置落在当前桌面工作区内
    HMONITOR hMon = MonitorFromPoint(POINT{ m_posX, m_posY }, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hMon, &mi)) {
        m_posX = std::clamp(m_posX, static_cast<int>(mi.rcWork.left), static_cast<int>(mi.rcWork.right - m_widthPx));
        m_posY = std::clamp(m_posY, static_cast<int>(mi.rcWork.top), static_cast<int>(mi.rcWork.bottom - m_heightPx));
    }

    SyncBounds(false);
    SampleBackdropLuminance();

    if (!CreateRenderResources()) {
        Destroy();
        return false;
    }

    if (!OnCreateContent()) {
        Destroy();
        return false;
    }

    if (!m_ctx->IsFullscreen()) {
        ShowWindow(m_overlayHwnd, SW_SHOWNOACTIVATE);
        SyncBounds(false);
        RenderNow();
    } else {
        m_fullscreenHidden = true;
    }

    return true;
}

void WidgetBase::Destroy() {
    OnDestroyContent();
    ReleaseRenderResources();

    if (m_overlayHwnd) {
        DestroyWindow(m_overlayHwnd);
        m_overlayHwnd = nullptr;
    }
    if (m_backdropHwnd) {
        DestroyWindow(m_backdropHwnd);
        m_backdropHwnd = nullptr;
    }
    m_lastRegionW = 0;
    m_lastRegionH = 0;
    m_ctx = nullptr;
}

bool WidgetBase::CreateRenderResources() {
    ReleaseRenderResources();
    if (!m_ctx || !m_overlayHwnd) {
        return false;
    }

    auto& graphics = m_ctx->Graphics();
    if (!graphics.CreateD2DDeviceContext(m_d2dContext)) {
        return false;
    }
    if (!graphics.CreateSwapChainForComposition(
            static_cast<UINT>(m_widthPx),
            static_cast<UINT>(m_heightPx),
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

void WidgetBase::ReleaseRenderResources() {
    if (m_d2dContext) {
        m_d2dContext->SetTarget(nullptr);
    }
    m_targetBitmap.Reset();
    m_dcompVisual.Reset();
    m_dcompTarget.Reset();
    m_swapChain.Reset();
    m_d2dContext.Reset();
}

bool WidgetBase::BindBackBuffer() {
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

void WidgetBase::ApplyBackdropAcrylic(bool /*isLightTheme*/) {
    GlassBackdrop::ApplyAcrylic(m_backdropHwnd, 0x06000000u);
}

void WidgetBase::UpdateBackdropRoundRegion() {
    if (!m_backdropHwnd || m_widthPx <= 0 || m_heightPx <= 0) {
        return;
    }
    if (m_widthPx == m_lastRegionW && m_heightPx == m_lastRegionH) {
        return;
    }
    m_lastRegionW = m_widthPx;
    m_lastRegionH = m_heightPx;

    GlassBackdrop::ApplyRoundedClip(m_backdropHwnd, m_widthPx, m_heightPx, m_cornerRadiusDip, m_dpiScale);
}

void WidgetBase::SyncBounds(bool elevateAboveDesktop) {
    if (!m_overlayHwnd) {
        return;
    }
    m_allowElevate = true;
    SetWindowPos(
        m_overlayHwnd,
        elevateAboveDesktop ? HWND_TOP : HWND_BOTTOM,
        m_posX,
        m_posY,
        m_widthPx,
        m_heightPx,
        SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    m_allowElevate = false;
}

void WidgetBase::SetPositionPx(int x, int y) {
    if (x == m_posX && y == m_posY) {
        return;
    }
    m_posX = x;
    m_posY = y;
    SyncBounds(false);
    SampleBackdropLuminance();
    RenderNow();
}

void WidgetBase::SampleBackdropLuminance() {
    if (!m_ctx) {
        return;
    }
    auto& gfx = m_ctx->Graphics();
    ID3D11Texture2D* rawTex = gfx.RawWallpaperTexture();
    ID3D11Device* d3dDev = gfx.D3DDevice();
    ID3D11DeviceContext* d3dCtx = gfx.D3DContext();
    if (!rawTex || !d3dDev || !d3dCtx) {
        m_useDarkInk = m_isLightTheme;
        return;
    }

    D3D11_TEXTURE2D_DESC srcDesc{};
    rawTex->GetDesc(&srcDesc);
    if (srcDesc.Width == 0 || srcDesc.Height == 0) {
        m_useDarkInk = m_isLightTheme;
        return;
    }

    D3D11_TEXTURE2D_DESC stDesc{};
    stDesc.Width = 1;
    stDesc.Height = 1;
    stDesc.MipLevels = 1;
    stDesc.ArraySize = 1;
    stDesc.Format = srcDesc.Format;
    stDesc.SampleDesc.Count = 1;
    stDesc.Usage = D3D11_USAGE_STAGING;
    stDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    if (FAILED(d3dDev->CreateTexture2D(&stDesc, nullptr, &staging))) {
        m_useDarkInk = m_isLightTheme;
        return;
    }

    const RECT& monRect = gfx.WallpaperMonitorRect();
    const float monW = static_cast<float>(std::max(1L, monRect.right - monRect.left));
    const float monH = static_cast<float>(std::max(1L, monRect.bottom - monRect.top));

    double lumaSum = 0.0;
    int count = 0;
    constexpr float kOffsets[3] = { 0.22f, 0.50f, 0.78f };
    for (float fy : kOffsets) {
        for (float fx : kOffsets) {
            float sx = static_cast<float>(m_posX) + static_cast<float>(m_widthPx) * fx;
            float sy = static_cast<float>(m_posY) + static_cast<float>(m_heightPx) * fy;
            float u = std::clamp((sx - static_cast<float>(monRect.left)) / monW, 0.0f, 0.999f);
            float v = std::clamp((sy - static_cast<float>(monRect.top)) / monH, 0.0f, 0.999f);

            UINT px = std::min(srcDesc.Width - 1u, static_cast<UINT>(u * static_cast<float>(srcDesc.Width)));
            UINT py = std::min(srcDesc.Height - 1u, static_cast<UINT>(v * static_cast<float>(srcDesc.Height)));
            D3D11_BOX box{ px, py, 0, px + 1, py + 1, 1 };
            d3dCtx->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, rawTex, 0, &box);

            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(d3dCtx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
                const auto* p = static_cast<const uint8_t*>(mapped.pData);
                float r = 0.0f, g = 0.0f, b = 0.0f;
                if (srcDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || srcDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
                    r = p[0] / 255.0f;
                    g = p[1] / 255.0f;
                    b = p[2] / 255.0f;
                } else {
                    // 默认 BGRA
                    b = p[0] / 255.0f;
                    g = p[1] / 255.0f;
                    r = p[2] / 255.0f;
                }
                d3dCtx->Unmap(staging.Get(), 0);
                lumaSum += 0.2126 * r + 0.7152 * g + 0.0722 * b;
                ++count;
            }
        }
    }

    if (count > 0) {
        m_backdropLuma = static_cast<float>(lumaSum / static_cast<double>(count));
        m_useDarkInk = (m_backdropLuma > 0.56f);
    } else {
        m_useDarkInk = m_isLightTheme;
    }
}

void WidgetBase::DrawGlassCapsule(ID2D1DeviceContext* dc) {
    if (!m_ctx || !dc) {
        return;
    }
    using Microsoft::WRL::ComPtr;
    ID2D1Factory1* factory = m_ctx->Graphics().D2DFactory();
    if (!factory) {
        return;
    }

    const D2D1_RECT_F localRect = D2D1::RectF(0.0f, 0.0f, m_widthDip, m_heightDip);
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(localRect, m_cornerRadiusDip, m_cornerRadiusDip);

    ComPtr<ID2D1RoundedRectangleGeometry> clipGeom;
    ComPtr<ID2D1Layer> clipLayer;
    if (SUCCEEDED(factory->CreateRoundedRectangleGeometry(rr, &clipGeom)) &&
        SUCCEEDED(dc->CreateLayer(&clipLayer))) {
        dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clipGeom.Get()), clipLayer.Get());

        // 1. 高通透液态玻璃微凸透镜折射采样（清晰透出真实桌面壁纸，绝不发灰发闷）
        if (ID2D1Bitmap1* blurredWallpaper = m_ctx->Graphics().BlurredWallpaper()) {
            const RECT& monRect = m_ctx->Graphics().WallpaperMonitorRect();
            const float monW = static_cast<float>(std::max(1L, monRect.right - monRect.left));
            const float monH = static_cast<float>(std::max(1L, monRect.bottom - monRect.top));
            const D2D1_SIZE_F bmpSz = blurredWallpaper->GetSize();
            const float rectWpx = m_widthDip * m_dpiScale;
            const float rectHpx = m_heightDip * m_dpiScale;

            float u0 = (static_cast<float>(m_posX) - static_cast<float>(monRect.left)) / monW;
            float v0 = (static_cast<float>(m_posY) - static_cast<float>(monRect.top)) / monH;
            float u1 = (static_cast<float>(m_posX) + rectWpx - static_cast<float>(monRect.left)) / monW;
            float v1 = (static_cast<float>(m_posY) + rectHpx - static_cast<float>(monRect.top)) / monH;

            // 1.8% 边缘微凸透镜折射感
            const float du = (u1 - u0) * 0.018f;
            const float dv = (v1 - v0) * 0.018f;
            u0 = std::clamp(u0 + du, 0.0f, 1.0f);
            v0 = std::clamp(v0 + dv, 0.0f, 1.0f);
            u1 = std::clamp(u1 - du, 0.0f, 1.0f);
            v1 = std::clamp(v1 - dv, 0.0f, 1.0f);

            if (u1 > u0 && v1 > v0) {
                const D2D1_RECT_F srcR = D2D1::RectF(
                    u0 * bmpSz.width, v0 * bmpSz.height,
                    u1 * bmpSz.width, v1 * bmpSz.height);
                dc->DrawBitmap(blurredWallpaper, localRect, 0.96f, D2D1_INTERPOLATION_MODE_LINEAR, srcR);
            }
        }

        // 2. 自适应清透晶体水膜（零灰块！亮壁纸用晶莹清透白水膜，暗壁纸用极轻通透暗水膜）
        D2D1_GRADIENT_STOP tintStops[3]{};
        if (m_useDarkInk) {
            tintStops[0] = { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.28f) };
            tintStops[1] = { 0.50f, D2D1::ColorF(0.98f, 0.99f, 1.0f, 0.12f) };
            tintStops[2] = { 1.0f, D2D1::ColorF(0.92f, 0.96f, 1.0f, 0.20f) };
        } else {
            tintStops[0] = { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.11f) };
            tintStops[1] = { 0.55f, D2D1::ColorF(0.90f, 0.95f, 1.0f, 0.03f) };
            tintStops[2] = { 1.0f, D2D1::ColorF(0.84f, 0.92f, 1.0f, 0.07f) };
        }
        ComPtr<ID2D1GradientStopCollection> tintCol;
        if (SUCCEEDED(dc->CreateGradientStopCollection(tintStops, 3, &tintCol))) {
            ComPtr<ID2D1LinearGradientBrush> tintBr;
            if (SUCCEEDED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(0.0f, 0.0f),
                        D2D1::Point2F(0.0f, m_heightDip)),
                    tintCol.Get(), &tintBr))) {
                dc->FillRectangle(localRect, tintBr.Get());
            }
        }

        // 3. 顶部液态曲面折光高光带
        D2D1_RECT_F topSheen = D2D1::RectF(0.0f, 0.0f, m_widthDip, std::min(m_heightDip * 0.28f, 34.0f));
        D2D1_GRADIENT_STOP sheenStops[2]{
            { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, m_useDarkInk ? 0.34f : 0.16f) },
            { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f) }
        };
        ComPtr<ID2D1GradientStopCollection> sheenCol;
        if (SUCCEEDED(dc->CreateGradientStopCollection(sheenStops, 2, &sheenCol))) {
            ComPtr<ID2D1LinearGradientBrush> sheenBr;
            if (SUCCEEDED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(0.0f, 0.0f),
                        D2D1::Point2F(0.0f, topSheen.bottom)),
                    sheenCol.Get(), &sheenBr))) {
                dc->FillRectangle(topSheen, sheenBr.Get());
            }
        }

        // 4. 底部柔和光学回光
        D2D1_RECT_F botGlow = D2D1::RectF(0.0f, m_heightDip - 16.0f, m_widthDip, m_heightDip);
        D2D1_GRADIENT_STOP botStops[2]{
            { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f) },
            { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, m_useDarkInk ? 0.20f : 0.08f) }
        };
        ComPtr<ID2D1GradientStopCollection> botCol;
        if (SUCCEEDED(dc->CreateGradientStopCollection(botStops, 2, &botCol))) {
            ComPtr<ID2D1LinearGradientBrush> botBr;
            if (SUCCEEDED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(0.0f, botGlow.top),
                        D2D1::Point2F(0.0f, botGlow.bottom)),
                    botCol.Get(), &botBr))) {
                dc->FillRectangle(botGlow, botBr.Get());
            }
        }

        dc->PopLayer();
    }

    // 5. 外圈极柔光学压边（自然浮出桌面，不生硬不发黑）
    ComPtr<ID2D1SolidColorBrush> outerRim;
    const D2D1_COLOR_F outerColor = m_useDarkInk
        ? D2D1::ColorF(0.10f, 0.18f, 0.30f, 0.14f)
        : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.24f);
    if (SUCCEEDED(dc->CreateSolidColorBrush(outerColor, &outerRim))) {
        dc->DrawRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(0.5f, 0.5f, m_widthDip - 0.5f, m_heightDip - 0.5f),
                std::max(m_cornerRadiusDip - 0.5f, 1.0f),
                std::max(m_cornerRadiusDip - 0.5f, 1.0f)),
            outerRim.Get(), 0.75f);
    }

    // 6. 晶莹液态玻璃折射内高光描边（左上受光最亮，中段通透收隐，底边回光）
    D2D1_GRADIENT_STOP rimStops[4]{};
    if (m_useDarkInk) {
        rimStops[0] = { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.88f) };
        rimStops[1] = { 0.32f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.34f) };
        rimStops[2] = { 0.72f, D2D1::ColorF(0.95f, 0.98f, 1.0f, 0.22f) };
        rimStops[3] = { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.62f) };
    } else {
        rimStops[0] = { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.50f) };
        rimStops[1] = { 0.30f, D2D1::ColorF(0.94f, 0.97f, 1.0f, 0.16f) };
        rimStops[2] = { 0.72f, D2D1::ColorF(0.88f, 0.94f, 1.0f, 0.08f) };
        rimStops[3] = { 1.0f, D2D1::ColorF(0.96f, 0.98f, 1.0f, 0.28f) };
    }
    ComPtr<ID2D1GradientStopCollection> rimCol;
    if (SUCCEEDED(dc->CreateGradientStopCollection(rimStops, 4, &rimCol))) {
        ComPtr<ID2D1LinearGradientBrush> rimBr;
        if (SUCCEEDED(dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(0.0f, 0.0f),
                    D2D1::Point2F(m_widthDip * 0.28f, m_heightDip)),
                rimCol.Get(), &rimBr))) {
            dc->DrawRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(1.1f, 1.1f, m_widthDip - 1.1f, m_heightDip - 1.1f),
                    std::max(m_cornerRadiusDip - 1.1f, 1.0f),
                    std::max(m_cornerRadiusDip - 1.1f, 1.0f)),
                rimBr.Get(), 1.15f);
        }
    }
}

void WidgetBase::RenderNow() {
    if (!m_d2dContext || !m_swapChain || !m_ctx || m_fullscreenHidden) {
        return;
    }

    m_d2dContext->BeginDraw();
    m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
    m_d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    if (ShouldDrawGlassBackground()) {
        DrawGlassCapsule(m_d2dContext.Get());
    }
    OnDrawContent(m_d2dContext.Get(), m_widthDip, m_heightDip, m_useDarkInk);

    HRESULT hr = m_d2dContext->EndDraw();
    if (SUCCEEDED(hr)) {
        hr = m_swapChain->Present(0, 0);
        if (SUCCEEDED(hr)) {
            if (IDCompositionDesktopDevice* dcomp = m_ctx->Graphics().DCompDevice()) {
                dcomp->Commit();
            }
            return;
        }
    }

    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == D2DERR_RECREATE_TARGET) {
        m_ctx->HandleDeviceLost();
    }
}

void WidgetBase::SetFullscreenHidden(bool hidden) {
    m_fullscreenHidden = hidden;
    OnFullscreenStateChanged(hidden);
    if (!m_overlayHwnd) {
        return;
    }
    if (hidden) {
        ShowWindow(m_overlayHwnd, SW_HIDE);
    } else {
        ShowWindow(m_overlayHwnd, SW_SHOWNOACTIVATE);
        SyncBounds(false);
        RenderNow();
    }
}

void WidgetBase::OnDesktopShown() {
    if (!m_fullscreenHidden && m_overlayHwnd) {
        SyncBounds(true);
    }
}

void WidgetBase::RefreshTheme(bool isLightTheme) {
    m_isLightTheme = isLightTheme;
    ApplyBackdropAcrylic(m_isLightTheme);
    SampleBackdropLuminance();
    RenderNow();
}

void WidgetBase::RefreshDisplayGeometry() {
    if (!m_overlayHwnd) {
        return;
    }
    m_dpiScale = static_cast<float>(GetDpiForWindow(m_overlayHwnd)) / 96.0f;
    m_widthPx = std::max(static_cast<int>(std::lround(m_widthDip * m_dpiScale)), 1);
    m_heightPx = std::max(static_cast<int>(std::lround(m_heightDip * m_dpiScale)), 1);
    m_lastRegionW = 0;
    m_lastRegionH = 0;

    if (m_swapChain && m_d2dContext) {
        m_d2dContext->SetTarget(nullptr);
        m_targetBitmap.Reset();
        m_swapChain->ResizeBuffers(2, static_cast<UINT>(m_widthPx), static_cast<UINT>(m_heightPx), DXGI_FORMAT_B8G8R8A8_UNORM, 0);
        BindBackBuffer();
    }
    SyncBounds(false);
    RenderNow();
}

void WidgetBase::OnDeviceLost() {
    OnDestroyContent();
    ReleaseRenderResources();
}

void WidgetBase::OnDeviceRestored() {
    if (CreateRenderResources()) {
        OnCreateContent();
        RenderNow();
    }
}

POINT WidgetBase::ApplyMagneticSnap(int rawX, int rawY) const {
    HMONITOR hMon = MonitorFromPoint(POINT{ rawX + m_widthPx / 2, rawY + m_heightPx / 2 }, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hMon, &mi)) {
        return POINT{ rawX, rawY };
    }

    const int margin = static_cast<int>(std::lround(16.0f * m_dpiScale));
    const int snap = static_cast<int>(std::lround(18.0f * m_dpiScale));

    int x = std::clamp(rawX, static_cast<int>(mi.rcWork.left), static_cast<int>(mi.rcWork.right - m_widthPx));
    int y = std::clamp(rawY, static_cast<int>(mi.rcWork.top), static_cast<int>(mi.rcWork.bottom - m_heightPx));

    const int leftEdge = static_cast<int>(mi.rcWork.left) + margin;
    const int rightEdge = static_cast<int>(mi.rcWork.right) - m_widthPx - margin;
    const int topEdge = static_cast<int>(mi.rcWork.top) + margin;
    const int bottomEdge = static_cast<int>(mi.rcWork.bottom) - m_heightPx - margin;

    if (std::abs(x - leftEdge) <= snap) {
        x = leftEdge;
    } else if (std::abs(x - rightEdge) <= snap) {
        x = rightEdge;
    }

    if (std::abs(y - topEdge) <= snap) {
        y = topEdge;
    } else if (std::abs(y - bottomEdge) <= snap) {
        y = bottomEdge;
    }

    return POINT{ x, y };
}

void WidgetBase::ShowContextMenu(POINT screenPt) {
    HMENU hMenu = CreatePopupMenu();
    if (!hMenu) {
        return;
    }

    AppendMenuW(hMenu, MF_STRING | (m_locked ? MF_CHECKED : MF_UNCHECKED), kMenuIdLockPos, L"锁定位置");
    OnAppendContextMenu(hMenu);
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, kMenuIdHideWidget, L"隐藏该组件");

    SetForegroundWindow(m_overlayHwnd);
    UINT cmd = TrackPopupMenuEx(
        hMenu,
        TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
        screenPt.x,
        screenPt.y,
        m_overlayHwnd,
        nullptr);
    PostMessageW(m_overlayHwnd, WM_NULL, 0, 0);
    DestroyMenu(hMenu);

    if (cmd == kMenuIdLockPos) {
        m_locked = !m_locked;
        if (m_callbacks.onLockedChanged) {
            m_callbacks.onLockedChanged(m_locked);
        }
    } else if (cmd == kMenuIdHideWidget) {
        if (m_callbacks.onRequestHide) {
            // 回调中将销毁本对象，调用后立即返回不再访问成员
            auto cb = m_callbacks.onRequestHide;
            cb();
        }
    } else if (cmd != 0) {
        OnContextMenuCommand(cmd);
    }
}

LRESULT CALLBACK WidgetBase::BackdropWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    return GlassBackdrop::HandleBackdropMessage(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK WidgetBase::OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    WidgetBase* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<WidgetBase*>(cs->lpCreateParams);
        if (self) {
            self->m_overlayHwnd = hwnd;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<WidgetBase*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self) {
        return self->HandleOverlayMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT WidgetBase::HandleOverlayMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    LRESULT customResult = 0;
    if (OnCustomMessage(msg, wParam, lParam, customResult)) {
        return customResult;
    }

    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_WINDOWPOSCHANGING: {
        auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
        if (wp && !m_allowElevate) {
            // 禁止 Overlay 自行改变 Z 序（避免落到 Backdrop 后方导致闪烁或升到其他软件之上）
            wp->flags |= SWP_NOZORDER;
        }
        return 0;
    }

    case WM_LBUTTONDOWN: {
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        if (OnPointerDown(dipX, dipY)) {
            return 0;
        }
        if (!m_locked) {
            POINT screenPt{};
            GetCursorPos(&screenPt);
            m_dragging = true;
            m_dragOffset.x = screenPt.x - m_posX;
            m_dragOffset.y = screenPt.y - m_posY;
            SetCapture(m_overlayHwnd);
        }
        return 0;
    }

    case WM_MOUSEMOVE: {
        if (m_dragging) {
            POINT screenPt{};
            GetCursorPos(&screenPt);
            POINT snapped = ApplyMagneticSnap(screenPt.x - m_dragOffset.x, screenPt.y - m_dragOffset.y);
            if (snapped.x != m_posX || snapped.y != m_posY) {
                m_posX = snapped.x;
                m_posY = snapped.y;
                SyncBounds(false);
                RenderNow();
            }
            return 0;
        }

        if (!m_trackingMouse) {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = m_overlayHwnd;
            TrackMouseEvent(&tme);
            m_trackingMouse = true;
        }
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        OnPointerMove(dipX, dipY);
        return 0;
    }

    case WM_MOUSELEAVE:
        m_trackingMouse = false;
        OnPointerLeave();
        return 0;

    case WM_LBUTTONUP: {
        if (m_dragging) {
            m_dragging = false;
            ReleaseCapture();
            SampleBackdropLuminance();
            RenderNow();
            if (m_callbacks.onPositionChanged) {
                m_callbacks.onPositionChanged(m_posX, m_posY);
            }
            return 0;
        }
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        OnPointerUp(dipX, dipY);
        return 0;
    }

    case WM_RBUTTONUP: {
        POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ClientToScreen(m_overlayHwnd, &pt);
        ShowContextMenu(pt);
        return 0;
    }

    case WM_TIMER:
        OnWidgetTimer(wParam);
        return 0;

    case WM_DPICHANGED: {
        RefreshDisplayGeometry();
        return 0;
    }

    default:
        return DefWindowProcW(m_overlayHwnd, msg, wParam, lParam);
    }
}

} // namespace lg
