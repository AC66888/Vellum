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
    m_tooltipFmt.Reset();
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

bool DockRenderer::BindBackBuffer() {
    if (!m_swapChain || !m_d2dContext) {
        return false;
    }

    m_d2dContext->SetTarget(nullptr);
    m_targetBitmap.Reset();

    ComPtr<IDXGISurface> surface;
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

    float left = state.tooltipAnchorX - pillW * 0.5f;
    left = std::clamp(left, 8.0f, std::max(8.0f, overlayDipW - pillW - 8.0f));
    float bottom = std::max(pillH + 4.0f, state.tooltipAnchorY);
    float top = bottom - pillH;
    D2D1_RECT_F pillR = D2D1::RectF(left, top, left + pillW, bottom);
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
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.96f, 0.97f, 0.99f, 0.88f * ta), &bgBr);
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.14f * ta), &rimBr);
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.10f, 0.12f, 0.16f, 0.96f * ta), &txtBr);
    } else {
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.11f, 0.13f, 0.18f, 0.84f * ta), &bgBr);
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

    // 底部居中指向小三角
    float tipX = std::clamp(state.tooltipAnchorX, pillR.left + 12.0f, pillR.right - 12.0f);
    ComPtr<ID2D1PathGeometry> triGeom;
    if (bgBr && SUCCEEDED(m_graphics->D2DFactory()->CreatePathGeometry(&triGeom))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(triGeom->Open(&sink))) {
            sink->BeginFigure(D2D1::Point2F(tipX - 5.0f, pillR.bottom - 0.5f), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(D2D1::Point2F(tipX + 5.0f, pillR.bottom - 0.5f));
            sink->AddLine(D2D1::Point2F(tipX, pillR.bottom + 4.5f));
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

HRESULT DockRenderer::Render(const DockRenderState& state) {
    if (!m_d2dContext || !m_swapChain || !m_graphics) {
        return E_FAIL;
    }

    m_d2dContext->BeginDraw();
    m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
    m_d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    const float overlayDipW = static_cast<float>(m_pixelWidth) / m_dpiScale;
    const float alpha = std::clamp(state.globalOpacity, 0.0f, 1.0f);

    if (alpha > 0.005f) {
        // 0. 仅在胶囊外沿绘制柔和深色投影描边环（绝不遮暗内部高通透液态玻璃，且零几何裁剪耗时）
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
                D2D1_RECT_F sr = D2D1::RectF(
                    state.capsuleRect.left - p.expand,
                    state.capsuleRect.top - p.expand * 0.30f + p.offsetY,
                    state.capsuleRect.right + p.expand,
                    state.capsuleRect.bottom + p.expand * 0.55f + p.offsetY);
                float rad = state.capsuleRadius + p.expand * 0.55f;
                m_d2dContext->DrawRoundedRectangle(D2D1::RoundedRect(sr, rad, rad), sb.Get(), p.strokeW);
            }
        }

        // 1~3. 真·GPU 硬件液态玻璃（零 DWM Acrylic 黑白块/直角溢出，1:1 壁纸高斯折射 + 曲面高光 + 1px 渐变玻璃描边）
        GlassBackdrop::DrawLiquidGlassSurface(
            m_d2dContext.Get(),
            m_graphics->D2DFactory(),
            m_graphics->BlurredWallpaper(),
            m_graphics->WallpaperMonitorRect(),
            state.capsuleRect,
            state.capsuleRadius,
            state.capsuleScreenLeftPx,
            state.capsuleScreenTopPx,
            m_dpiScale,
            alpha,
            state.isLightTheme,
            state.isDragHovering);

        // 4. 三段式 1px 半透明浅色垂直分隔线
        if (!state.separatorXs.empty()) {
            const float cy = (state.capsuleRect.top + state.capsuleRect.bottom) * 0.5f - 1.0f;
            const float halfH = state.baseIconSize * 0.36f;
            D2D1_GRADIENT_STOP sepStops[3]{
                { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f * alpha) },
                { 0.5f, D2D1::ColorF(1.0f, 1.0f, 1.0f, (state.isLightTheme ? 0.52f : 0.38f) * alpha) },
                { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f * alpha) }
            };
            ComPtr<ID2D1GradientStopCollection> sepCol;
            if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(sepStops, 3, &sepCol))) {
                for (float sepX : state.separatorXs) {
                    ComPtr<ID2D1LinearGradientBrush> sepBr;
                    if (SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                            D2D1::LinearGradientBrushProperties(D2D1::Point2F(sepX, cy - halfH), D2D1::Point2F(sepX, cy + halfH)),
                            sepCol.Get(), &sepBr))) {
                        m_d2dContext->DrawLine(
                            D2D1::Point2F(sepX, cy - halfH),
                            D2D1::Point2F(sepX, cy + halfH),
                            sepBr.Get(),
                            1.0f);
                    }
                }
            }
        }

        // 5. 图标与底座轻阴影（已按需移除底部运行小白点，视觉更纯净）
        ComPtr<ID2D1SolidColorBrush> shadowBrush;
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.22f * alpha), &shadowBrush);

        for (const auto& icon : state.icons) {
            float half = icon.drawSize * 0.5f;
            D2D1_RECT_F dest = D2D1::RectF(
                icon.centerX - half,
                icon.centerY - half,
                icon.centerX + half,
                icon.centerY + half);

            if (shadowBrush) {
                D2D1_ELLIPSE shadow = D2D1::Ellipse(
                    D2D1::Point2F(icon.centerX, state.capsuleRect.bottom - 7.5f),
                    icon.drawSize * 0.30f,
                    2.6f);
                m_d2dContext->FillEllipse(shadow, shadowBrush.Get());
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

        // 6. 悬停圆角毛玻璃名称气泡（Tooltip）
        DrawTooltip(state, overlayDipW, alpha);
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
