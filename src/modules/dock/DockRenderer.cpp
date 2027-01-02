#include "modules/dock/DockRenderer.h"
#include "core/GlassBackdrop.h"
#include "core/GraphicsDevice.h"

#include <algorithm>
#include <cmath>

namespace lg {

using Microsoft::WRL::ComPtr;

DockRenderer::~DockRenderer() {
    Shutdown();
}

bool DockRenderer::Initialize(
    GraphicsDevice& graphics,
    HWND overlayHwnd,
    UINT pixelWidth,
    UINT pixelHeight,
    float dpiScale) {
    Shutdown();

    m_graphics = &graphics;
    m_overlayHwnd = overlayHwnd;
    m_pixelWidth = std::max(pixelWidth, 1u);
    m_pixelHeight = std::max(pixelHeight, 1u);
    m_dpiScale = dpiScale;

    if (!m_graphics->CreateD2DDeviceContext(m_d2dContext)) {
        return false;
    }

    if (!m_graphics->CreateSwapChainForComposition(m_pixelWidth, m_pixelHeight, m_swapChain)) {
        return false;
    }

    if (!BindBackBuffer()) {
        return false;
    }

    if (ID3D11Device* d3dDev = m_graphics->D3DDevice()) {
        m_glassEffect.Initialize(d3dDev);
    }

    if (IDWriteFactory* dw = m_graphics->DWriteFactory()) {
        if (SUCCEEDED(dw->CreateTextFormat(
                L"Segoe UI",
                nullptr,
                DWRITE_FONT_WEIGHT_MEDIUM,
                DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL,
                12.0f,
                L"zh-CN",
                &m_tooltipFmt))) {
            m_tooltipFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            m_tooltipFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_tooltipFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
        if (SUCCEEDED(dw->CreateTextFormat(
                L"Segoe UI",
                nullptr,
                DWRITE_FONT_WEIGHT_BOLD,
                DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL,
                10.0f,
                L"zh-CN",
                &m_badgeFmt))) {
            m_badgeFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            m_badgeFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_badgeFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }

    IDCompositionDesktopDevice* dcomp = m_graphics->DCompDevice();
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

void DockRenderer::Shutdown() {
    if (m_d2dContext) {
        m_d2dContext->SetTarget(nullptr);
    }
    ReleaseOpticalGlassTargets();
    m_backdropCapture.Shutdown();
    m_glassEffect.Shutdown();
    m_tooltipFmt.Reset();
    m_badgeFmt.Reset();
    m_swapChainRTV.Reset();
    m_targetBitmap.Reset();
    m_dcompVisual.Reset();
    m_dcompTarget.Reset();
    m_swapChain.Reset();
    m_d2dContext.Reset();
    m_graphics = nullptr;
    m_overlayHwnd = nullptr;
    m_pixelWidth = 0;
    m_pixelHeight = 0;
}

bool DockRenderer::EnsureOpticalGlassTargets() {
    if (!m_graphics || !m_graphics->D3DDevice() || m_pixelWidth == 0 || m_pixelHeight == 0) {
        return false;
    }
    if (m_blurTex && m_blurSRV && m_blurRTV && m_blurW == m_pixelWidth && m_blurH == m_pixelHeight) {
        return true;
    }
    ReleaseOpticalGlassTargets();
    D3D11_TEXTURE2D_DESC td{};
    td.Width = m_pixelWidth;
    td.Height = m_pixelHeight;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    ID3D11Device* dev = m_graphics->D3DDevice();
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &m_blurTex)) ||
        FAILED(dev->CreateShaderResourceView(m_blurTex.Get(), nullptr, &m_blurSRV)) ||
        FAILED(dev->CreateRenderTargetView(m_blurTex.Get(), nullptr, &m_blurRTV))) {
        ReleaseOpticalGlassTargets();
        return false;
    }
    m_blurW = m_pixelWidth;
    m_blurH = m_pixelHeight;
    m_lastBackdropMs = 0;
    return true;
}

void DockRenderer::ReleaseOpticalGlassTargets() {
    m_blurRTV.Reset();
    m_blurSRV.Reset();
    m_blurTex.Reset();
    m_blurW = 0;
    m_blurH = 0;
    m_lastBackdropMs = 0;
}

bool DockRenderer::BindBackBuffer() {
    if (!m_swapChain || !m_d2dContext) {
        return false;
    }

    m_d2dContext->SetTarget(nullptr);
    m_targetBitmap.Reset();
    m_swapChainRTV.Reset();

    ComPtr<IDXGISurface> surface;
    if (FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&surface)))) {
        return false;
    }

    if (m_graphics && m_graphics->D3DDevice()) {
        ComPtr<ID3D11Texture2D> backBufTex;
        if (SUCCEEDED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBufTex)))) {
            m_graphics->D3DDevice()->CreateRenderTargetView(backBufTex.Get(), nullptr, &m_swapChainRTV);
        }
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

bool DockRenderer::Resize(UINT pixelWidth, UINT pixelHeight, float dpiScale) {
    pixelWidth = std::max(pixelWidth, 1u);
    pixelHeight = std::max(pixelHeight, 1u);

    if (pixelWidth == m_pixelWidth && pixelHeight == m_pixelHeight && dpiScale == m_dpiScale) {
        return true;
    }

    m_pixelWidth = pixelWidth;
    m_pixelHeight = pixelHeight;
    m_dpiScale = dpiScale;

    if (!m_swapChain || !m_d2dContext) {
        return false;
    }

    m_d2dContext->SetTarget(nullptr);
    m_targetBitmap.Reset();
    m_swapChainRTV.Reset();

    HRESULT hr = m_swapChain->ResizeBuffers(2, m_pixelWidth, m_pixelHeight, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
    if (FAILED(hr)) {
        return false;
    }

    return BindBackBuffer();
}

void DockRenderer::DrawBuiltinIcon(const DockRenderIcon& icon, float alpha) {
    const float half = icon.drawSize * 0.5f;
    const D2D1_RECT_F dest = D2D1::RectF(
        icon.centerX - half,
        icon.centerY - half,
        icon.centerX + half,
        icon.centerY + half);
    const float s = icon.drawSize;
    const float inset = s * 0.06f;
    const D2D1_RECT_F sq = D2D1::RectF(dest.left + inset, dest.top + inset, dest.right - inset, dest.bottom - inset);
    const float sqW = sq.right - sq.left;
    const float r = sqW * 0.24f;
    const D2D1_ROUNDED_RECT tile = D2D1::RoundedRect(sq, r, r);

    auto drawSquircleBg = [&](D2D1_COLOR_F topCol, D2D1_COLOR_F botCol) {
        D2D1_GRADIENT_STOP stops[2]{ { 0.0f, topCol }, { 1.0f, botCol } };
        ComPtr<ID2D1GradientStopCollection> col;
        if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(stops, 2, &col))) {
            ComPtr<ID2D1LinearGradientBrush> br;
            if (SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(sq.left, sq.top), D2D1::Point2F(sq.left, sq.bottom)),
                    col.Get(), &br))) {
                m_d2dContext->FillRoundedRectangle(tile, br.Get());
            }
        }
        ComPtr<ID2D1SolidColorBrush> rim;
        if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.45f * alpha), &rim))) {
            m_d2dContext->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(sq.left + 0.6f, sq.top + 0.6f, sq.right - 0.6f, sq.bottom - 0.6f),
                                  std::max(r - 0.6f, 1.0f), std::max(r - 0.6f, 1.0f)),
                rim.Get(), 1.0f);
        }
    };

    if (icon.builtin == DockBuiltinIcon::Launchpad) {
        // macOS 风格彩色九宫格启动台矢量图标
        drawSquircleBg(
            D2D1::ColorF(0.22f, 0.25f, 0.34f, 0.92f * alpha),
            D2D1::ColorF(0.11f, 0.13f, 0.19f, 0.96f * alpha));

        static constexpr D2D1_COLOR_F kGridColors[9] = {
            { 0.99f, 0.38f, 0.36f, 1.0f }, // 红
            { 1.00f, 0.64f, 0.20f, 1.0f }, // 橙
            { 0.98f, 0.84f, 0.24f, 1.0f }, // 黄
            { 0.34f, 0.84f, 0.46f, 1.0f }, // 绿
            { 0.22f, 0.78f, 0.96f, 1.0f }, // 青
            { 0.25f, 0.56f, 1.00f, 1.0f }, // 蓝
            { 0.62f, 0.42f, 0.98f, 1.0f }, // 紫
            { 0.96f, 0.38f, 0.72f, 1.0f }, // 粉
            { 0.40f, 0.90f, 0.76f, 1.0f }  // 薄荷
        };

        const float pad = sqW * 0.18f;
        const float gap = sqW * 0.08f;
        const float cell = (sqW - pad * 2.0f - gap * 2.0f) / 3.0f;
        const float cr = cell * 0.28f;
        for (int row = 0; row < 3; ++row) {
            for (int col = 0; col < 3; ++col) {
                D2D1_COLOR_F c = kGridColors[row * 3 + col];
                c.a = 0.96f * alpha;
                ComPtr<ID2D1SolidColorBrush> br;
                if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(c, &br))) {
                    float x = sq.left + pad + col * (cell + gap);
                    float y = sq.top + pad + row * (cell + gap);
                    m_d2dContext->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(x, y, x + cell, y + cell), cr, cr),
                        br.Get());
                }
            }
        }
        return;
    }

    if (icon.builtin == DockBuiltinIcon::Settings) {
        // 精致金属灰圆角底座 + 8 齿高精度设置齿轮
        drawSquircleBg(
            D2D1::ColorF(0.46f, 0.50f, 0.58f, 0.92f * alpha),
            D2D1::ColorF(0.24f, 0.27f, 0.34f, 0.96f * alpha));

        ComPtr<ID2D1SolidColorBrush> fg, innerBr;
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.97f, 1.0f, 0.96f * alpha), &fg);
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.22f, 0.25f, 0.31f, 0.95f * alpha), &innerBr);
        if (fg && innerBr) {
            constexpr float kPi = 3.14159265f;
            const float rOuter = sqW * 0.34f;
            const float rRing = sqW * 0.25f;
            const float rHole = sqW * 0.115f;
            const float toothW = sqW * 0.088f;
            for (int i = 0; i < 8; ++i) {
                float ang = static_cast<float>(i) * (kPi * 0.25f);
                float c = std::cos(ang);
                float sn = std::sin(ang);
                m_d2dContext->DrawLine(
                    D2D1::Point2F(icon.centerX + c * (rRing * 0.72f), icon.centerY + sn * (rRing * 0.72f)),
                    D2D1::Point2F(icon.centerX + c * rOuter, icon.centerY + sn * rOuter),
                    fg.Get(),
                    toothW);
            }
            m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(icon.centerX, icon.centerY), rRing, rRing), fg.Get());
            m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(icon.centerX, icon.centerY), rHole, rHole), innerBr.Get());
        }
        return;
    }

    if (icon.builtin == DockBuiltinIcon::ControlCenter) {
        // 控制中心液态蓝圆角底座 + 双开关滑块矢量图标
        drawSquircleBg(
            D2D1::ColorF(0.26f, 0.56f, 0.98f, 0.90f * alpha),
            D2D1::ColorF(0.14f, 0.34f, 0.78f, 0.95f * alpha));

        ComPtr<ID2D1SolidColorBrush> track, knob;
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.42f * alpha), &track);
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f * alpha), &knob);
        if (track && knob) {
            float pillW = sqW * 0.56f;
            float pillH = sqW * 0.21f;
            float px = icon.centerX - pillW * 0.5f;
            float y1 = icon.centerY - sqW * 0.14f;
            float y2 = icon.centerY + sqW * 0.14f;
            m_d2dContext->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(px, y1 - pillH * 0.5f, px + pillW, y1 + pillH * 0.5f), pillH * 0.5f, pillH * 0.5f),
                track.Get());
            m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px + pillH * 0.52f, y1), pillH * 0.40f, pillH * 0.40f), knob.Get());

            m_d2dContext->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(px, y2 - pillH * 0.5f, px + pillW, y2 + pillH * 0.5f), pillH * 0.5f, pillH * 0.5f),
                track.Get());
            m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px + pillW - pillH * 0.52f, y2), pillH * 0.40f, pillH * 0.40f), knob.Get());
        }
        return;
    }

    if (icon.builtin == DockBuiltinIcon::Folder) {
        // macOS 风格天蓝磨砂文件夹矢量回退
        ComPtr<ID2D1SolidColorBrush> tabBr, frontBr, rimBr;
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.24f, 0.62f, 0.96f, 0.92f * alpha), &tabBr);
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.38f, 0.76f, 1.00f, 0.96f * alpha), &frontBr);
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.45f * alpha), &rimBr);
        if (tabBr && frontBr) {
            D2D1_RECT_F backR = D2D1::RectF(sq.left + sqW * 0.04f, sq.top + sqW * 0.12f, sq.left + sqW * 0.48f, sq.top + sqW * 0.42f);
            m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(backR, sqW * 0.08f, sqW * 0.08f), tabBr.Get());
            D2D1_RECT_F bodyR = D2D1::RectF(sq.left + sqW * 0.04f, sq.top + sqW * 0.22f, sq.right - sqW * 0.04f, sq.bottom - sqW * 0.08f);
            m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(bodyR, sqW * 0.12f, sqW * 0.12f), frontBr.Get());
            if (rimBr) {
                m_d2dContext->DrawRoundedRectangle(D2D1::RoundedRect(bodyR, sqW * 0.12f, sqW * 0.12f), rimBr.Get(), 1.0f);
            }
        }
        return;
    }

    if (icon.builtin == DockBuiltinIcon::RecycleBinEmpty || icon.builtin == DockBuiltinIcon::RecycleBinFull) {
        // 精致半透明玻璃金属网纹回收站（区分空/满状态）
        const bool isFull = (icon.builtin == DockBuiltinIcon::RecycleBinFull);
        const float topY = sq.top + sqW * 0.16f;
        const float botY = sq.bottom - sqW * 0.06f;
        const float topHalf = sqW * 0.34f;
        const float botHalf = sqW * 0.26f;

        // 满状态：顶部探出的微褶纸团
        if (isFull) {
            ComPtr<ID2D1SolidColorBrush> paper1, paper2;
            m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.97f, 1.0f, 0.92f * alpha), &paper1);
            m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.80f, 0.87f, 0.96f, 0.88f * alpha), &paper2);
            if (paper2) {
                m_d2dContext->FillEllipse(
                    D2D1::Ellipse(D2D1::Point2F(icon.centerX + sqW * 0.10f, topY + sqW * 0.02f), sqW * 0.15f, sqW * 0.11f),
                    paper2.Get());
            }
            if (paper1) {
                m_d2dContext->FillEllipse(
                    D2D1::Ellipse(D2D1::Point2F(icon.centerX - sqW * 0.07f, topY + sqW * 0.01f), sqW * 0.16f, sqW * 0.12f),
                    paper1.Get());
            }
        }

        // 梯形桶身路径
        ComPtr<ID2D1PathGeometry> bodyGeom;
        if (SUCCEEDED(m_graphics->D2DFactory()->CreatePathGeometry(&bodyGeom))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(bodyGeom->Open(&sink))) {
                sink->BeginFigure(D2D1::Point2F(icon.centerX - topHalf, topY), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(icon.centerX + topHalf, topY));
                sink->AddLine(D2D1::Point2F(icon.centerX + botHalf, botY));
                sink->AddLine(D2D1::Point2F(icon.centerX - botHalf, botY));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
            }

            D2D1_GRADIENT_STOP binStops[2]{
                { 0.0f, D2D1::ColorF(0.86f, 0.90f, 0.96f, (isFull ? 0.58f : 0.42f) * alpha) },
                { 1.0f, D2D1::ColorF(0.55f, 0.60f, 0.68f, (isFull ? 0.78f : 0.66f) * alpha) }
            };
            ComPtr<ID2D1GradientStopCollection> binCol;
            if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(binStops, 2, &binCol))) {
                ComPtr<ID2D1LinearGradientBrush> binBr;
                if (SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(icon.centerX, topY), D2D1::Point2F(icon.centerX, botY)),
                        binCol.Get(), &binBr))) {
                    m_d2dContext->FillGeometry(bodyGeom.Get(), binBr.Get());
                }
            }

            ComPtr<ID2D1SolidColorBrush> rimBr, ribBr;
            m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.72f * alpha), &rimBr);
            m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.34f * alpha), &ribBr);
            if (ribBr) {
                for (int i = -1; i <= 1; ++i) {
                    float t = static_cast<float>(i) * 0.42f;
                    m_d2dContext->DrawLine(
                        D2D1::Point2F(icon.centerX + topHalf * t, topY + sqW * 0.08f),
                        D2D1::Point2F(icon.centerX + botHalf * t, botY - sqW * 0.07f),
                        ribBr.Get(), 1.2f);
                }
            }
            if (rimBr) {
                m_d2dContext->DrawGeometry(bodyGeom.Get(), rimBr.Get(), 1.2f);
                m_d2dContext->DrawEllipse(
                    D2D1::Ellipse(D2D1::Point2F(icon.centerX, topY), topHalf, sqW * 0.055f),
                    rimBr.Get(), 1.25f);
            }
        }
    }
}

void DockRenderer::DrawIconReflection(const DockRenderState& state, const DockRenderIcon& icon, float half, float alpha) {
    ID2D1Bitmap1* bitmap = icon.bitmap;
    if (!bitmap) {
        return;
    }
    const D2D1_SIZE_U px = bitmap->GetPixelSize();
    if (px.width == 0 || px.height == 0) {
        return;
    }

    const float ratio = std::clamp(state.reflectionRatio, 0.0f, 1.0f);
    const float gap = 1.0f;
    const int strips = 8;
    const float bandDip = icon.drawSize * ratio / static_cast<float>(strips);
    if (bandDip <= 0.05f) {
        return;
    }

    const bool acrossX = state.vertical;                          // 左右停靠沿 X 做倒影
    const bool positive = (state.edge == 0 || state.edge == 3);    // Bottom / Right 朝正方向
    const float bitmapW = static_cast<float>(px.width);
    const float bitmapH = static_cast<float>(px.height);

    for (int s = 0; s < strips; ++s) {
        // 对齐 Lume：opacity = 1 - t^2(3-2t)，t 由近及远
        const float t = (static_cast<float>(s) + 0.5f) / static_cast<float>(strips);
        const float fade = 1.0f - t * t * (3.0f - 2.0f * t);
        const float opacity = fade * icon.opacity * alpha * 0.7f;
        if (opacity <= 0.003f) {
            continue;
        }

        D2D1_RECT_F src{};
        D2D1_RECT_F dst{};
        const float bandIndex = static_cast<float>(s);

        if (!acrossX) {
            const float bandPx = bitmapH * ratio / static_cast<float>(strips);
            const float sy1 = bitmapH - bandPx * bandIndex;
            const float sy0 = sy1 - bandPx;
            src = D2D1::RectF(0.0f, sy0, bitmapW, sy1);
            const float dy0 = positive
                ? (icon.centerY + half + gap + bandDip * bandIndex)
                : (icon.centerY - half - gap - bandDip * (bandIndex + 1.0f));
            dst = D2D1::RectF(icon.centerX - half, dy0, icon.centerX + half, dy0 + bandDip);
        } else {
            const float bandPx = bitmapW * ratio / static_cast<float>(strips);
            const float sx1 = bitmapW - bandPx * bandIndex;
            const float sx0 = sx1 - bandPx;
            src = D2D1::RectF(sx0, 0.0f, sx1, bitmapH);
            const float dx0 = positive
                ? (icon.centerX + half + gap + bandDip * bandIndex)
                : (icon.centerX - half - gap - bandDip * (bandIndex + 1.0f));
            dst = D2D1::RectF(dx0, icon.centerY - half, dx0 + bandDip, icon.centerY + half);
        }

        m_d2dContext->DrawBitmap(bitmap, dst, opacity, D2D1_INTERPOLATION_MODE_LINEAR, &src, nullptr);
    }
}

void DockRenderer::DrawTooltip(const DockRenderState& state, float overlayDipW, float alpha) {
    const float ta = std::clamp(state.tooltipAlpha * alpha, 0.0f, 1.0f);
    if (ta <= 0.01f || state.tooltipText.empty() || !m_tooltipFmt || !m_graphics) {
        return;
    }

    float textW = 72.0f;
    if (IDWriteFactory* dw = m_graphics->DWriteFactory()) {
        ComPtr<IDWriteTextLayout> layout;
        if (SUCCEEDED(dw->CreateTextLayout(
                state.tooltipText.c_str(),
                static_cast<UINT32>(state.tooltipText.size()),
                m_tooltipFmt.Get(),
                220.0f,
                24.0f,
                &layout))) {
            DWRITE_TEXT_METRICS metrics{};
            if (SUCCEEDED(layout->GetMetrics(&metrics))) {
                textW = metrics.widthIncludingTrailingWhitespace;
            }
        }
    }

    const float padX = 12.0f;
    const float pillW = std::clamp(textW + padX * 2.0f, 52.0f, 210.0f);
    const float pillH = 26.0f;
    const float radius = 9.0f;
    const float overlayDipH = static_cast<float>(m_pixelHeight) / std::max(0.5f, m_dpiScale);
    const int edgeNow = std::clamp(state.edge, 0, 3);

    float left = 0.0f;
    float top = 0.0f;
    if (edgeNow == 0) {
        // Bottom：气泡在图标上方，尖角朝下
        left = std::clamp(state.tooltipAnchorX - pillW * 0.5f, 8.0f, std::max(8.0f, overlayDipW - pillW - 8.0f));
        const float bottom = std::clamp(state.tooltipAnchorY, pillH + 4.0f, std::max(pillH + 4.0f, overlayDipH - 8.0f));
        top = bottom - pillH;
    } else if (edgeNow == 1) {
        // Top：气泡在图标下方，尖角朝上
        left = std::clamp(state.tooltipAnchorX - pillW * 0.5f, 8.0f, std::max(8.0f, overlayDipW - pillW - 8.0f));
        top = std::clamp(state.tooltipAnchorY, 4.0f, std::max(4.0f, overlayDipH - pillH - 4.0f));
    } else if (edgeNow == 2) {
        // Left：气泡在图标右侧，尖角朝左
        left = std::clamp(state.tooltipAnchorX, 4.0f, std::max(4.0f, overlayDipW - pillW - 4.0f));
        top = std::clamp(state.tooltipAnchorY - pillH * 0.5f, 8.0f, std::max(8.0f, overlayDipH - pillH - 8.0f));
    } else {
        // Right：气泡在图标左侧，尖角朝右
        left = std::clamp(state.tooltipAnchorX - pillW, 4.0f, std::max(4.0f, overlayDipW - pillW - 4.0f));
        top = std::clamp(state.tooltipAnchorY - pillH * 0.5f, 8.0f, std::max(8.0f, overlayDipH - pillH - 8.0f));
    }
    D2D1_RECT_F pillR = D2D1::RectF(left, top, left + pillW, top + pillH);
    D2D1_ROUNDED_RECT pillRR = D2D1::RoundedRect(pillR, radius, radius);

    // 气泡柔和投影
    ComPtr<ID2D1SolidColorBrush> shBr;
    if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.24f * ta), &shBr))) {
        D2D1_RECT_F shR = D2D1::RectF(pillR.left - 1.5f, pillR.top + 2.0f, pillR.right + 1.5f, pillR.bottom + 4.0f);
        m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(shR, radius + 1.5f, radius + 1.5f), shBr.Get());
    }

    // 磨砂玻璃气泡底色 + 1px 高光描边
    ComPtr<ID2D1SolidColorBrush> bgBr, rimBr, txtBr;
    if (state.isLightTheme) {
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.96f, 0.97f, 0.99f, 0.90f * ta), &bgBr);
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.14f * ta), &rimBr);
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.10f, 0.12f, 0.16f, 0.96f * ta), &txtBr);
    } else {
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.11f, 0.13f, 0.18f, 0.86f * ta), &bgBr);
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.32f * ta), &rimBr);
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f * ta), &txtBr);
    }

    if (bgBr) {
        m_d2dContext->FillRoundedRectangle(pillRR, bgBr.Get());
    }
    if (rimBr) {
        m_d2dContext->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(pillR.left + 0.5f, pillR.top + 0.5f, pillR.right - 0.5f, pillR.bottom - 0.5f),
                              radius - 0.5f, radius - 0.5f),
            rimBr.Get(), 1.0f);
    }

    // 随停靠边旋转的指向小三角
    ComPtr<ID2D1PathGeometry> triGeom;
    if (bgBr && SUCCEEDED(m_graphics->D2DFactory()->CreatePathGeometry(&triGeom))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(triGeom->Open(&sink))) {
            if (edgeNow == 0) {
                const float tipX = std::clamp(state.tooltipAnchorX, pillR.left + 12.0f, pillR.right - 12.0f);
                sink->BeginFigure(D2D1::Point2F(tipX - 5.0f, pillR.bottom - 0.5f), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(tipX + 5.0f, pillR.bottom - 0.5f));
                sink->AddLine(D2D1::Point2F(tipX, pillR.bottom + 4.5f));
            } else if (edgeNow == 1) {
                const float tipX = std::clamp(state.tooltipAnchorX, pillR.left + 12.0f, pillR.right - 12.0f);
                sink->BeginFigure(D2D1::Point2F(tipX - 5.0f, pillR.top + 0.5f), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(tipX + 5.0f, pillR.top + 0.5f));
                sink->AddLine(D2D1::Point2F(tipX, pillR.top - 4.5f));
            } else if (edgeNow == 2) {
                const float tipY = std::clamp(state.tooltipAnchorY, pillR.top + 8.0f, pillR.bottom - 8.0f);
                sink->BeginFigure(D2D1::Point2F(pillR.left + 0.5f, tipY - 5.0f), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(pillR.left + 0.5f, tipY + 5.0f));
                sink->AddLine(D2D1::Point2F(pillR.left - 4.5f, tipY));
            } else {
                const float tipY = std::clamp(state.tooltipAnchorY, pillR.top + 8.0f, pillR.bottom - 8.0f);
                sink->BeginFigure(D2D1::Point2F(pillR.right - 0.5f, tipY - 5.0f), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(pillR.right - 0.5f, tipY + 5.0f));
                sink->AddLine(D2D1::Point2F(pillR.right + 4.5f, tipY));
            }
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            m_d2dContext->FillGeometry(triGeom.Get(), bgBr.Get());
        }
    }

    if (txtBr) {
        m_d2dContext->DrawTextW(
            state.tooltipText.c_str(),
            static_cast<UINT32>(state.tooltipText.size()),
            m_tooltipFmt.Get(),
            pillR,
            txtBr.Get());
    }
}

void DockRenderer::DrawPreviewGallery(const DockRenderState& state, float alpha) {
    const float a = std::clamp(state.previewAlpha, 0.0f, 1.0f) * alpha;
    if (a <= 0.01f || state.previewCards.empty()) {
        return;
    }
    constexpr float kCardW = 280.0f;
    constexpr float kRowH = 28.0f;
    constexpr float kPadY = 8.0f;
    constexpr float kGap = 10.0f;
    constexpr float kRadius = 14.0f;

    const bool vertical = state.vertical;
    const int edge = std::clamp(state.edge, 0, 3);
    const size_t n = state.previewCards.size();
    const float cardH = kPadY * 2.0f + kRowH * static_cast<float>(n);

    const float capsuleAlongStart = vertical ? state.capsuleRect.top : state.capsuleRect.left;
    const float capsuleAlongLen = vertical ? (state.capsuleRect.bottom - state.capsuleRect.top)
                                           : (state.capsuleRect.right - state.capsuleRect.left);
    const float capsuleAcrossStart = vertical ? state.capsuleRect.left : state.capsuleRect.top;
    const float capsuleThickness = vertical ? (state.capsuleRect.right - state.capsuleRect.left)
                                            : (state.capsuleRect.bottom - state.capsuleRect.top);

    float gx0 = 0.0f, gy0 = 0.0f;
    if (!vertical) {
        gx0 = capsuleAlongStart + (capsuleAlongLen - kCardW) * 0.5f;
        gy0 = (edge == 0) ? (capsuleAcrossStart - kGap - cardH)
                          : (capsuleAcrossStart + capsuleThickness + kGap);
    } else {
        gy0 = capsuleAlongStart + (capsuleAlongLen - cardH) * 0.5f;
        gx0 = (edge == 2) ? (capsuleAcrossStart - kGap - kCardW)
                          : (capsuleAcrossStart + capsuleThickness + kGap);
    }

    ComPtr<ID2D1SolidColorBrush> panelBr, borderBr, titleBr, subBr, hoverBr, dotBr;
    m_d2dContext->CreateSolidColorBrush(
        state.isLightTheme ? D2D1::ColorF(0.98f, 0.98f, 0.99f, 0.80f * a)
                           : D2D1::ColorF(0.10f, 0.11f, 0.13f, 0.78f * a), &panelBr);
    m_d2dContext->CreateSolidColorBrush(
        state.isLightTheme ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.08f * a)
                           : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.13f * a), &borderBr);
    m_d2dContext->CreateSolidColorBrush(
        state.isLightTheme ? D2D1::ColorF(0.08f, 0.09f, 0.11f, 0.94f * a)
                           : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.95f * a), &titleBr);
    m_d2dContext->CreateSolidColorBrush(
        state.isLightTheme ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.05f * a)
                           : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.085f * a), &hoverBr);
    m_d2dContext->CreateSolidColorBrush(
        state.isLightTheme ? D2D1::ColorF(0.20f, 0.52f, 1.0f, 0.90f * a)
                           : D2D1::ColorF(0.42f, 0.78f, 1.0f, 0.92f * a), &dotBr);

    const D2D1_RECT_F panelRect = D2D1::RectF(gx0, gy0, gx0 + kCardW, gy0 + cardH);
    if (panelBr) {
        m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(panelRect, kRadius, kRadius), panelBr.Get());
    }
    if (borderBr) {
        m_d2dContext->DrawRoundedRectangle(D2D1::RoundedRect(panelRect, kRadius, kRadius), borderBr.Get(), 1.0f);
    }

    for (size_t i = 0; i < n; ++i) {
        const auto& card = state.previewCards[i];
        const float rowY = gy0 + kPadY + static_cast<float>(i) * kRowH;
        const D2D1_RECT_F rowRect = D2D1::RectF(gx0 + 6.0f, rowY, gx0 + kCardW - 6.0f, rowY + kRowH);
        const bool hovered = (static_cast<int>(i) == state.previewHoverCard);

        if (hovered && hoverBr) {
            m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(rowRect, 7.0f, 7.0f), hoverBr.Get());
        }

        // 序号小圆点
        if (dotBr) {
            const D2D1_POINT_2F dotC = D2D1::Point2F(gx0 + 20.0f, rowY + kRowH * 0.5f);
            m_d2dContext->FillEllipse(D2D1::Ellipse(dotC, 3.4f, 3.4f), dotBr.Get());
        }

        // 窗口标题（单行，超出自动裁切）
        if (titleBr && m_tooltipFmt) {
            const D2D1_RECT_F textRect = D2D1::RectF(gx0 + 32.0f, rowY, gx0 + kCardW - 14.0f, rowY + kRowH);
            m_d2dContext->DrawTextW(
                card.title.c_str(),
                static_cast<UINT32>(card.title.size()),
                m_tooltipFmt.Get(),
                textRect,
                titleBr.Get());
        }
    }
}

HRESULT DockRenderer::Render(const DockRenderState& state) {
    if (!m_d2dContext || !m_swapChain || !m_graphics) {
        return E_FAIL;
    }

    const float overlayDipW = static_cast<float>(m_pixelWidth) / m_dpiScale;
    const float alpha = std::clamp(state.globalOpacity, 0.0f, 1.0f);

    // Pass 1: WebGL-grade GPU 实时光学液态玻璃折射（SDF circleMap 曲面折射 + 7通道色散 + Dual-Kawase + 双侧方向高光）
    bool usedGpuOpticalGlass = false;
    if (alpha > 0.005f && m_swapChainRTV && EnsureOpticalGlassTargets()) {
        ID3D11Device* d3dDev = m_graphics->D3DDevice();
        ID3D11DeviceContext* d3dCtx = m_graphics->D3DContext();
        if (d3dDev && d3dCtx) {
            const int sx = static_cast<int>(std::lround(state.capsuleScreenLeftPx));
            const int sy = static_cast<int>(std::lround(state.capsuleScreenTopPx));
            const ULONGLONG nowMs = GetTickCount64();
            const bool moved = (sx != m_lastBackdropScreenX || sy != m_lastBackdropScreenY);
            if (m_lastBackdropMs == 0 || moved || (nowMs - m_lastBackdropMs >= 33) || !m_backdropCapture.RawBackdropSRV()) {
                m_lastBackdropMs = nowMs;
                m_lastBackdropScreenX = sx;
                m_lastBackdropScreenY = sy;
                const RECT monRc = m_graphics->WallpaperMonitorRect();
                const RECT dockScreen{ sx, sy, sx + static_cast<int>(m_pixelWidth), sy + static_cast<int>(m_pixelHeight) };
                m_backdropCapture.Update(
                    d3dDev, d3dCtx,
                    m_graphics->RawWallpaperTexture(),
                    monRc, dockScreen,
                    m_pixelWidth, m_pixelHeight);
                if (m_backdropCapture.RawBackdropSRV() && m_blurRTV) {
                    m_glassEffect.RunLightLiquidBlur(
                        d3dCtx, m_backdropCapture.RawBackdropSRV(),
                        m_blurRTV.Get(), m_pixelWidth, m_pixelHeight);
                }
            }

            if (m_backdropCapture.RawBackdropSRV() && m_blurSRV) {
                const D2D1_RECT_F& cr = state.capsuleRect;
                GlassPanelParams gp{};
                gp.centerX = ((cr.left + cr.right) * 0.5f) * m_dpiScale;
                gp.centerY = ((cr.top + cr.bottom) * 0.5f) * m_dpiScale;
                gp.halfW = ((cr.right - cr.left) * 0.5f) * m_dpiScale;
                gp.halfH = ((cr.bottom - cr.top) * 0.5f) * m_dpiScale;
                gp.cornerRadius = state.capsuleRadius * m_dpiScale;
                gp.refractionHeight = 18.0f;
                gp.refractionAmount = 22.0f;
                gp.depthEffect = 0.28f;
                gp.dispersion = 0.30f;
                gp.saturation = 1.22f;
                gp.frostMix = 0.10f;
                gp.specularIntensity = state.isDragHovering ? 1.35f : 1.10f;
                gp.tintR = state.themeSurfaceFill.r;
                gp.tintG = state.themeSurfaceFill.g;
                gp.tintB = state.themeSurfaceFill.b;
                gp.tintA = std::clamp(state.themeSurfaceFill.a * 0.45f, 0.02f, 0.26f);
                gp.dpiScale = m_dpiScale;
                gp.opacity = alpha;
                gp.highlightAngle = 0.785398f;
                usedGpuOpticalGlass = m_glassEffect.RenderGlassPanel(
                    d3dCtx,
                    m_backdropCapture.RawBackdropSRV(),
                    m_blurSRV.Get(),
                    m_swapChainRTV.Get(),
                    m_pixelWidth,
                    m_pixelHeight,
                    gp);
            }
        }
    }

    m_d2dContext->SetTarget(m_targetBitmap.Get());
    m_d2dContext->BeginDraw();
    m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
    if (!usedGpuOpticalGlass) {
        m_d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    }

    if (alpha > 0.005f) {
        if (!usedGpuOpticalGlass) {
        // 0. 仅在胶囊外沿绘制柔和深色投影描边环（GPU 光学着色器不可用时的兜底）
        struct ShadowRing {
            float expand;
            float offsetY;
            float strokeW;
            float opacity;
        };
        static constexpr ShadowRing kRings[] = {
            { 6.5f, 4.5f, 5.5f, 0.045f },
            { 3.5f, 2.8f, 4.0f, 0.075f },
            { 1.2f, 1.4f, 2.4f, 0.110f }
        };
        for (const auto& p : kRings) {
            ComPtr<ID2D1SolidColorBrush> sb;
            if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(
                    D2D1::ColorF(0.0f, 0.0f, 0.0f, p.opacity * alpha), &sb))) {
                // 投影朝屏幕外一侧扩散更多，随停靠边翻转
                const int edgeNow = std::clamp(state.edge, 0, 3);
                D2D1_RECT_F sr = state.capsuleRect;
                if (edgeNow == 0 || edgeNow == 1) {
                    const float outer = (edgeNow == 0) ? 0.55f : 0.30f;
                    const float inner = (edgeNow == 0) ? 0.30f : 0.55f;
                    const float dy = (edgeNow == 0) ? p.offsetY : -p.offsetY;
                    sr.top -= p.expand * inner;
                    sr.bottom += p.expand * outer;
                    sr.top += dy;
                    sr.bottom += dy;
                } else {
                    const float outer = (edgeNow == 3) ? 0.55f : 0.30f;
                    const float inner = (edgeNow == 3) ? 0.30f : 0.55f;
                    const float dx = (edgeNow == 3) ? p.offsetY : -p.offsetY;
                    sr.left -= p.expand * inner;
                    sr.right += p.expand * outer;
                    sr.left += dx;
                    sr.right += dx;
                }
                float rad = state.capsuleRadius + p.expand * 0.55f;
                m_d2dContext->DrawRoundedRectangle(D2D1::RoundedRect(sr, rad, rad), sb.Get(), p.strokeW);
            }
        }

        // 1~3. 复刻 v7 liquid 晶莹高透液态玻璃胶囊（清透壁纸采样 + 轻烟熏晶体层 + 对角折射高光 + 1.15px 晶体亮边）
        {
            const D2D1_RECT_F cr = state.capsuleRect;
            const float rad = state.capsuleRadius;
            const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(cr, rad, rad);

            // 严格圆角内裁切，杜绝四角直角溢出
            ComPtr<ID2D1RoundedRectangleGeometry> clipGeo;
            ComPtr<ID2D1Layer> clipLayer;
            bool layerOn = false;
            if (SUCCEEDED(m_graphics->D2DFactory()->CreateRoundedRectangleGeometry(rr, &clipGeo)) &&
                SUCCEEDED(m_d2dContext->CreateLayer(&clipLayer))) {
                m_d2dContext->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), clipGeo.Get()), clipLayer.Get());
                layerOn = true;
            }

            // 高清轻模糊壁纸 1:1 屏幕坐标采样，让背景色彩像水晶一样透亮折射
            ID2D1Bitmap1* wp = m_graphics->SharpWallpaper() ? m_graphics->SharpWallpaper() : m_graphics->BlurredWallpaper();
            const RECT monRc = m_graphics->WallpaperMonitorRect();
            const float monW = static_cast<float>(std::max(1L, monRc.right - monRc.left));
            const float monH = static_cast<float>(std::max(1L, monRc.bottom - monRc.top));
            if (wp && monW > 1.0f && monH > 1.0f) {
                const D2D1_SIZE_F bsz = wp->GetSize();
                const float screenL = state.capsuleScreenLeftPx + cr.left * m_dpiScale;
                const float screenT = state.capsuleScreenTopPx + cr.top * m_dpiScale;
                const float screenR = state.capsuleScreenLeftPx + cr.right * m_dpiScale;
                const float screenB = state.capsuleScreenTopPx + cr.bottom * m_dpiScale;
                const float u0 = std::clamp((screenL - static_cast<float>(monRc.left)) / monW, 0.0f, 1.0f);
                const float v0 = std::clamp((screenT - static_cast<float>(monRc.top)) / monH, 0.0f, 1.0f);
                const float u1 = std::clamp((screenR - static_cast<float>(monRc.left)) / monW, 0.0f, 1.0f);
                const float v1 = std::clamp((screenB - static_cast<float>(monRc.top)) / monH, 0.0f, 1.0f);
                if (u1 > u0 && v1 > v0) {
                    m_d2dContext->DrawBitmap(
                        wp, cr, alpha * 0.94f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
                        D2D1::RectF(u0 * bsz.width, v0 * bsz.height, u1 * bsz.width, v1 * bsz.height));
                }
            }

            // 轻盈通透晶体底色（彻底告别浑浊黑灰，保留饱满底层色彩）
            ComPtr<ID2D1SolidColorBrush> veilBr;
            const D2D1::ColorF veilCol = state.isLightTheme
                ? D2D1::ColorF(245.0f / 255.0f, 250.0f / 255.0f, 255.0f / 255.0f, 0.30f * alpha)
                : D2D1::ColorF(10.0f / 255.0f, 18.0f / 255.0f, 32.0f / 255.0f, 0.22f * alpha);
            if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(veilCol, &veilBr))) {
                m_d2dContext->FillRoundedRectangle(rr, veilBr.Get());
            }

            // 对角晶体微光渐变层（左上受光 16% -> 中部 3% -> 右下回光 10%）
            {
                D2D1_GRADIENT_STOP sheenStops[3]{
                    { 0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, (state.isLightTheme ? 0.24f : 0.16f) * alpha) },
                    { 0.48f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.03f * alpha) },
                    { 1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, (state.isLightTheme ? 0.16f : 0.10f) * alpha) }
                };
                ComPtr<ID2D1GradientStopCollection> col;
                if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(sheenStops, 3, &col))) {
                    ComPtr<ID2D1LinearGradientBrush> br;
                    if (SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                            D2D1::LinearGradientBrushProperties(D2D1::Point2F(cr.left, cr.top), D2D1::Point2F(cr.right, cr.bottom)),
                            col.Get(), &br))) {
                        m_d2dContext->FillRoundedRectangle(rr, br.Get());
                    }
                }
            }

            // 顶部液态弯月面折射高光（3 DIP 锐利高光 + 14 DIP 柔和过渡）
            {
                D2D1_GRADIENT_STOP topStops[3]{
                    { 0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, (state.isLightTheme ? 0.56f : 0.44f) * alpha) },
                    { 0.22f, D2D1::ColorF(1.0f, 1.0f, 1.0f, (state.isLightTheme ? 0.22f : 0.14f) * alpha) },
                    { 1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f) }
                };
                ComPtr<ID2D1GradientStopCollection> col;
                if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(topStops, 3, &col))) {
                    const D2D1_RECT_F band = D2D1::RectF(cr.left, cr.top, cr.right, cr.top + 14.0f);
                    ComPtr<ID2D1LinearGradientBrush> br;
                    if (SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                            D2D1::LinearGradientBrushProperties(D2D1::Point2F(band.left, band.top), D2D1::Point2F(band.left, band.bottom)),
                            col.Get(), &br))) {
                        m_d2dContext->FillRectangle(band, br.Get());
                    }
                }
            }

            // 底部清透反光带
            {
                D2D1_GRADIENT_STOP botStops[2]{
                    { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f) },
                    { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, (state.isLightTheme ? 0.24f : 0.15f) * alpha) }
                };
                ComPtr<ID2D1GradientStopCollection> col;
                if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(botStops, 2, &col))) {
                    const D2D1_RECT_F band = D2D1::RectF(cr.left, cr.bottom - 5.0f, cr.right, cr.bottom);
                    ComPtr<ID2D1LinearGradientBrush> br;
                    if (SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                            D2D1::LinearGradientBrushProperties(D2D1::Point2F(band.left, band.top), D2D1::Point2F(band.left, band.bottom)),
                            col.Get(), &br))) {
                        m_d2dContext->FillRectangle(band, br.Get());
                    }
                }
            }

            // 悬停图标底部柔和晶光光晕
            for (const auto& icon : state.icons) {
                if (!icon.isHovered) {
                    continue;
                }
                const float auraR = std::max(28.0f, icon.drawSize * 0.64f);
                D2D1_GRADIENT_STOP auraStops[2]{
                    { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, (state.isLightTheme ? 0.28f : 0.20f) * alpha) },
                    { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f) }
                };
                ComPtr<ID2D1GradientStopCollection> auraCol;
                if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(auraStops, 2, &auraCol))) {
                    ComPtr<ID2D1RadialGradientBrush> auraBr;
                    const D2D1_POINT_2F center = D2D1::Point2F(icon.centerX, (cr.top + cr.bottom) * 0.5f);
                    if (SUCCEEDED(m_d2dContext->CreateRadialGradientBrush(
                            D2D1::RadialGradientBrushProperties(center, D2D1::Point2F(0.0f, 0.0f), auraR, auraR),
                            auraCol.Get(), &auraBr))) {
                        m_d2dContext->FillEllipse(D2D1::Ellipse(center, auraR, auraR), auraBr.Get());
                    }
                }
                break;
            }

            if (layerOn) {
                m_d2dContext->PopLayer();
            }

            // 极细外轮廓压边（仅 0.22 防止纯白背景丢边）+ 标志性 1.15px 对角晶体亮描边（复刻 v7 liquid）
            ComPtr<ID2D1SolidColorBrush> darkRim;
            if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.22f * alpha), &darkRim))) {
                m_d2dContext->DrawRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(cr.left + 0.35f, cr.top + 0.35f, cr.right - 0.35f, cr.bottom - 0.35f),
                        std::max(rad - 0.35f, 1.0f), std::max(rad - 0.35f, 1.0f)),
                    darkRim.Get(), 0.7f);
            }

            const D2D1_ROUNDED_RECT er = D2D1::RoundedRect(
                D2D1::RectF(cr.left + 0.85f, cr.top + 0.85f, cr.right - 0.85f, cr.bottom - 0.85f),
                std::max(rad - 0.85f, 1.0f), std::max(rad - 0.85f, 1.0f));
            if (state.isDragHovering) {
                ComPtr<ID2D1SolidColorBrush> rimBr;
                if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(
                        D2D1::ColorF(0.62f, 0.90f, 1.0f, 0.82f * alpha), &rimBr))) {
                    m_d2dContext->DrawRoundedRectangle(er, rimBr.Get(), 1.45f);
                }
            } else {
                D2D1_GRADIENT_STOP rimStops[4]{
                    { 0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.66f * alpha) },
                    { 0.35f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f * alpha) },
                    { 0.72f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f * alpha) },
                    { 1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.44f * alpha) }
                };
                ComPtr<ID2D1GradientStopCollection> rimCol;
                if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(rimStops, 4, &rimCol))) {
                    ComPtr<ID2D1LinearGradientBrush> rimBr;
                    if (SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                            D2D1::LinearGradientBrushProperties(
                                D2D1::Point2F(cr.left, cr.top),
                                D2D1::Point2F(cr.right, cr.bottom)),
                            rimCol.Get(), &rimBr))) {
                        m_d2dContext->DrawRoundedRectangle(er, rimBr.Get(), 1.15f);
                    }
                }
            }
        }
        } else if (state.isDragHovering) {
            const D2D1_RECT_F& cr = state.capsuleRect;
            const float rad = state.capsuleRadius;
            ComPtr<ID2D1SolidColorBrush> rimBr;
            if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(
                    D2D1::ColorF(0.55f, 0.88f, 1.0f, 0.85f * alpha), &rimBr))) {
                const D2D1_ROUNDED_RECT er = D2D1::RoundedRect(
                    D2D1::RectF(cr.left + 1.0f, cr.top + 1.0f, cr.right - 1.0f, cr.bottom - 1.0f),
                    std::max(rad - 1.0f, 1.0f), std::max(rad - 1.0f, 1.0f));
                m_d2dContext->DrawRoundedRectangle(er, rimBr.Get(), 1.6f);
            }
        }

        // 4. 三段式 1px 半透明分隔线（横向停靠为竖线，纵向停靠为横线）
        if (!state.separatorXs.empty()) {
            const float cx = (state.capsuleRect.left + state.capsuleRect.right) * 0.5f;
            const float cy = (state.capsuleRect.top + state.capsuleRect.bottom) * 0.5f;
            const float halfLen = state.baseIconSize * 0.36f;
            D2D1_GRADIENT_STOP sepStops[3]{
                { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f * alpha) },
                { 0.5f, D2D1::ColorF(1.0f, 1.0f, 1.0f, (state.isLightTheme ? 0.52f : 0.38f) * alpha) },
                { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f * alpha) }
            };
            ComPtr<ID2D1GradientStopCollection> sepCol;
            if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(sepStops, 3, &sepCol))) {
                for (float sep : state.separatorXs) {
                    const D2D1_POINT_2F p0 = state.vertical
                        ? D2D1::Point2F(cx - halfLen, sep)
                        : D2D1::Point2F(sep, cy - halfLen);
                    const D2D1_POINT_2F p1 = state.vertical
                        ? D2D1::Point2F(cx + halfLen, sep)
                        : D2D1::Point2F(sep, cy + halfLen);
                    ComPtr<ID2D1LinearGradientBrush> sepBr;
                    if (SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                            D2D1::LinearGradientBrushProperties(p0, p1),
                            sepCol.Get(), &sepBr))) {
                        m_d2dContext->DrawLine(p0, p1, sepBr.Get(), 1.0f);
                    }
                }
            }
        }

        // 5. 图标与底座轻阴影
        ComPtr<ID2D1SolidColorBrush> shadowBrush;
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.22f * alpha), &shadowBrush);

        const int edgeNow = std::clamp(state.edge, 0, 3);
        for (const auto& icon : state.icons) {
            float half = icon.drawSize * 0.5f;
            D2D1_RECT_F dest = D2D1::RectF(
                icon.centerX - half,
                icon.centerY - half,
                icon.centerX + half,
                icon.centerY + half);

            if (shadowBrush) {
                const D2D1_POINT_2F shadowCenter = (edgeNow == 0 || edgeNow == 1)
                    ? D2D1::Point2F(icon.centerX, (edgeNow == 0 ? state.capsuleRect.bottom : state.capsuleRect.top) + (edgeNow == 0 ? -7.5f : 7.5f))
                    : D2D1::Point2F((edgeNow == 2 ? state.capsuleRect.left : state.capsuleRect.right) + (edgeNow == 2 ? 7.5f : -7.5f), icon.centerY);
                const D2D1_ELLIPSE shadow = D2D1::Ellipse(shadowCenter, icon.drawSize * 0.30f, 2.6f);
                m_d2dContext->FillEllipse(shadow, shadowBrush.Get());
            }

            // 图标倒影（镜像 + 衰减）
            if (state.reflection && state.reflectionRatio > 0.01f) {
                DrawIconReflection(state, icon, half, alpha);
            }

            if (icon.bitmap) {
                m_d2dContext->DrawBitmap(
                    icon.bitmap,
                    dest,
                    icon.opacity * alpha,
                    D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            } else if (icon.builtin != DockBuiltinIcon::None) {
                DrawBuiltinIcon(icon, alpha);
            }
        }

        // 5b. 运行指示胶囊（macOS / Win11 风格精致微光短横条，悬停时轻微延展）
        {
            ComPtr<ID2D1SolidColorBrush> runBrush;
            ComPtr<ID2D1SolidColorBrush> glowBrush;
            const D2D1::ColorF runColor = state.isLightTheme
                ? D2D1::ColorF(0.10f, 0.12f, 0.18f, 0.72f * alpha)
                : D2D1::ColorF(0.92f, 0.96f, 1.0f, 0.90f * alpha);
            const D2D1::ColorF glowColor = state.isLightTheme
                ? D2D1::ColorF(0.10f, 0.12f, 0.18f, 0.18f * alpha)
                : D2D1::ColorF(0.60f, 0.82f, 1.0f, 0.32f * alpha);
            if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(runColor, &runBrush))) {
                m_d2dContext->CreateSolidColorBrush(glowColor, &glowBrush);
                for (const auto& icon : state.icons) {
                    if (!icon.isRunning) {
                        continue;
                    }
                    const float halfMajor = icon.isHovered ? 4.2f : 2.6f;
                    const float halfMinor = 1.25f;
                    float px = icon.centerX;
                    float py = icon.centerY;
                    D2D1_RECT_F pillR{};
                    switch (edgeNow) {
                    case 0:
                        py = state.capsuleRect.bottom - 5.2f;
                        pillR = D2D1::RectF(px - halfMajor, py - halfMinor, px + halfMajor, py + halfMinor);
                        break;
                    case 1:
                        py = state.capsuleRect.top + 5.2f;
                        pillR = D2D1::RectF(px - halfMajor, py - halfMinor, px + halfMajor, py + halfMinor);
                        break;
                    case 2:
                        px = state.capsuleRect.left + 5.2f;
                        pillR = D2D1::RectF(px - halfMinor, py - halfMajor, px + halfMinor, py + halfMajor);
                        break;
                    default:
                        px = state.capsuleRect.right - 5.2f;
                        pillR = D2D1::RectF(px - halfMinor, py - halfMajor, px + halfMinor, py + halfMajor);
                        break;
                    }
                    if (glowBrush) {
                        const D2D1_RECT_F gr = D2D1::RectF(pillR.left - 1.4f, pillR.top - 1.0f, pillR.right + 1.4f, pillR.bottom + 1.0f);
                        m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(gr, 2.2f, 2.2f), glowBrush.Get());
                    }
                    m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(pillR, 1.25f, 1.25f), runBrush.Get());
                }
            }
        }

        // 5c. 窗口数徽章（横向与左右竖向 Dock 均完整支持）
        {
            ComPtr<ID2D1SolidColorBrush> badgeBg, badgeRim, badgeFg;
            m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.10f, 0.13f, 0.19f, 0.88f * alpha), &badgeBg);
            m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.30f * alpha), &badgeRim);
            m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.96f, 0.98f, 1.0f, 0.96f * alpha), &badgeFg);
            for (const auto& icon : state.icons) {
                if (icon.windowCount < 2 || !badgeBg) {
                    continue;
                }
                const float r = std::max(6.5f, icon.drawSize * 0.16f);
                const float bx = icon.centerX + icon.drawSize * 0.34f;
                const float by = icon.centerY - icon.drawSize * 0.34f;
                const D2D1_ELLIPSE el = D2D1::Ellipse(D2D1::Point2F(bx, by), r, r);
                m_d2dContext->FillEllipse(el, badgeBg.Get());
                if (badgeRim) {
                    m_d2dContext->DrawEllipse(el, badgeRim.Get(), 0.85f);
                }
                if (badgeFg && m_badgeFmt) {
                    wchar_t buf[8]{};
                    swprintf_s(buf, L"%d", std::min(icon.windowCount, 99));
                    const D2D1_RECT_F br = D2D1::RectF(bx - r, by - r, bx + r, by + r);
                    m_d2dContext->DrawTextW(buf, static_cast<UINT32>(wcslen(buf)), m_badgeFmt.Get(), br, badgeFg.Get());
                }
            }
        }

        // 6. 悬停圆角毛玻璃名称气泡（Tooltip）
        DrawTooltip(state, overlayDipW, alpha);
        // 7. 窗口预览已升级为独立 DirectComposition 液态玻璃浮窗 + 全屏 Aero Peek，不再绘制旧浅灰内嵌列表
    }

    HRESULT hr = m_d2dContext->EndDraw();
    if (FAILED(hr)) {
        return hr;
    }

    hr = m_swapChain->Present(0, 0);
    if (FAILED(hr)) {
        return hr;
    }

    if (IDCompositionDesktopDevice* dcomp = m_graphics->DCompDevice()) {
        dcomp->Commit();
    }

    return S_OK;
}

} // namespace lg
