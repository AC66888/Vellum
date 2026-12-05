#include "modules/widgets/MusicWidget.h"
#include "core/AppContext.h"
#include "core/MediaService.h"

namespace lg {

MusicWidget::MusicWidget()
    : WidgetBase(312.0f, 106.0f, 22.0f) {}

MusicWidget::~MusicWidget() {
    Destroy();
}

bool MusicWidget::OnCreateContent() {
    if (!Context()) {
        return false;
    }

    IDWriteFactory* dw = Context()->Graphics().DWriteFactory();
    if (!dw) {
        return false;
    }

    if (FAILED(dw->CreateTextFormat(
            L"Segoe UI",
            nullptr,
            DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            15.0f,
            L"zh-CN",
            &m_titleFormat))) {
        return false;
    }
    m_titleFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    m_titleFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
    Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
    if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(m_titleFormat.Get(), &ellipsis))) {
        m_titleFormat->SetTrimming(&trim, ellipsis.Get());
    }

    if (FAILED(dw->CreateTextFormat(
            L"Segoe UI",
            nullptr,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            12.5f,
            L"zh-CN",
            &m_artistFormat))) {
        return false;
    }
    m_artistFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    m_artistFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    Microsoft::WRL::ComPtr<IDWriteInlineObject> artistEllipsis;
    if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(m_artistFormat.Get(), &artistEllipsis))) {
        m_artistFormat->SetTrimming(&trim, artistEllipsis.Get());
    }

    // 复用全局共享 MediaService，零重复订阅与封面解码
    Context()->Media().AddListener(this, [this]() {
        RenderNow();
    });

    return true;
}

void MusicWidget::OnDestroyContent() {
    if (Context()) {
        Context()->Media().RemoveListener(this);
    }
    m_artistFormat.Reset();
    m_titleFormat.Reset();
}

D2D1_RECT_F MusicWidget::GetButtonRect(TransportButton btn) const {
    constexpr float top = 62.0f;
    constexpr float size = 30.0f;
    switch (btn) {
    case TransportButton::Prev:
        return D2D1::RectF(108.0f, top, 108.0f + size, top + size);
    case TransportButton::PlayPause:
        return D2D1::RectF(152.0f, top, 152.0f + size, top + size);
    case TransportButton::Next:
        return D2D1::RectF(196.0f, top, 196.0f + size, top + size);
    default:
        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }
}

MusicWidget::TransportButton MusicWidget::HitTestButton(float dipX, float dipY) const {
    constexpr TransportButton buttons[3] = {
        TransportButton::Prev,
        TransportButton::PlayPause,
        TransportButton::Next
    };
    for (auto b : buttons) {
        D2D1_RECT_F r = GetButtonRect(b);
        if (dipX >= r.left && dipX <= r.right && dipY >= r.top && dipY <= r.bottom) {
            return b;
        }
    }
    return TransportButton::None;
}

bool MusicWidget::OnPointerDown(float dipX, float dipY) {
    TransportButton hit = HitTestButton(dipX, dipY);
    if (hit != TransportButton::None) {
        m_pressedBtn = hit;
        RenderNow();
        return true;
    }
    return false;
}

void MusicWidget::OnPointerMove(float dipX, float dipY) {
    TransportButton hit = HitTestButton(dipX, dipY);
    if (hit != m_hoveredBtn) {
        m_hoveredBtn = hit;
        RenderNow();
    }
}

void MusicWidget::OnPointerLeave() {
    if (m_hoveredBtn != TransportButton::None || m_pressedBtn != TransportButton::None) {
        m_hoveredBtn = TransportButton::None;
        m_pressedBtn = TransportButton::None;
        RenderNow();
    }
}

void MusicWidget::OnPointerUp(float dipX, float dipY) {
    if (m_pressedBtn != TransportButton::None) {
        TransportButton released = HitTestButton(dipX, dipY);
        TransportButton active = m_pressedBtn;
        m_pressedBtn = TransportButton::None;
        if (released == active) {
            TriggerTransportAction(active);
        }
        RenderNow();
    }
}

void MusicWidget::TriggerTransportAction(TransportButton btn) {
    if (!Context()) {
        return;
    }
    switch (btn) {
    case TransportButton::Prev:
        Context()->Media().TrySkipPrevious();
        break;
    case TransportButton::PlayPause:
        Context()->Media().TryTogglePlayPause();
        break;
    case TransportButton::Next:
        Context()->Media().TrySkipNext();
        break;
    default:
        break;
    }
}

void MusicWidget::OnDrawContent(ID2D1DeviceContext* dc, float widthDip, float /*heightDip*/, bool isLightTheme) {
    using Microsoft::WRL::ComPtr;
    if (!Context()) {
        return;
    }

    const MediaState& media = Context()->Media().State();
    const D2D1_RECT_F coverRect = D2D1::RectF(15.0f, 15.0f, 91.0f, 91.0f);
    const D2D1_ROUNDED_RECT coverRounded = D2D1::RoundedRect(coverRect, 14.0f, 14.0f);

    if (media.coverBitmap) {
        ComPtr<ID2D1RoundedRectangleGeometry> clipGeom;
        if (SUCCEEDED(Context()->Graphics().D2DFactory()->CreateRoundedRectangleGeometry(coverRounded, &clipGeom))) {
            ComPtr<ID2D1Layer> layer;
            if (SUCCEEDED(dc->CreateLayer(&layer))) {
                dc->PushLayer(D2D1::LayerParameters(coverRect, clipGeom.Get()), layer.Get());
                dc->DrawBitmap(media.coverBitmap, coverRect, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                dc->PopLayer();
            }
        }
    } else {
        ComPtr<ID2D1SolidColorBrush> placeholderBrush;
        dc->CreateSolidColorBrush(
            isLightTheme ? D2D1::ColorF(0.15f, 0.20f, 0.30f, 0.12f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f),
            &placeholderBrush);
        if (placeholderBrush) {
            dc->FillRoundedRectangle(coverRounded, placeholderBrush.Get());
        }
        ComPtr<ID2D1SolidColorBrush> noteBrush;
        dc->CreateSolidColorBrush(
            isLightTheme ? D2D1::ColorF(0.15f, 0.22f, 0.35f, 0.55f) : D2D1::ColorF(0.85f, 0.92f, 1.0f, 0.65f),
            &noteBrush);
        if (noteBrush) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(47.0f, 64.0f), 6.0f, 4.5f), noteBrush.Get());
            dc->DrawLine(D2D1::Point2F(52.0f, 63.0f), D2D1::Point2F(52.0f, 40.0f), noteBrush.Get(), 2.2f);
            dc->DrawLine(D2D1::Point2F(52.0f, 40.0f), D2D1::Point2F(64.0f, 44.0f), noteBrush.Get(), 2.6f);
        }
    }

    ComPtr<ID2D1SolidColorBrush> coverBorderBrush;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, isLightTheme ? 0.45f : 0.25f), &coverBorderBrush);
    if (coverBorderBrush) {
        dc->DrawRoundedRectangle(coverRounded, coverBorderBrush.Get(), 0.8f);
    }

    D2D1_COLOR_F titleColor = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f);
    D2D1_COLOR_F artistColor = D2D1::ColorF(0.90f, 0.95f, 1.0f, 0.78f);

    ComPtr<ID2D1SolidColorBrush> titleBrush;
    ComPtr<ID2D1SolidColorBrush> artistBrush;
    dc->CreateSolidColorBrush(titleColor, &titleBrush);
    dc->CreateSolidColorBrush(artistColor, &artistBrush);

    if (m_titleFormat && titleBrush) {
        D2D1_RECT_F titleRect = D2D1::RectF(106.0f, 15.0f, widthDip - 16.0f, 37.0f);
        dc->DrawTextW(media.title.c_str(), static_cast<UINT32>(media.title.size()), m_titleFormat.Get(), titleRect, titleBrush.Get());
    }
    if (m_artistFormat && artistBrush) {
        D2D1_RECT_F artistRect = D2D1::RectF(106.0f, 37.0f, widthDip - 16.0f, 56.0f);
        dc->DrawTextW(media.artist.c_str(), static_cast<UINT32>(media.artist.size()), m_artistFormat.Get(), artistRect, artistBrush.Get());
    }

    ComPtr<ID2D1SolidColorBrush> hoverBgBrush;
    dc->CreateSolidColorBrush(
        isLightTheme ? D2D1::ColorF(0.10f, 0.15f, 0.25f, 0.12f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f),
        &hoverBgBrush);

    ComPtr<ID2D1SolidColorBrush> playBgBrush;
    dc->CreateSolidColorBrush(
        isLightTheme ? D2D1::ColorF(0.10f, 0.15f, 0.25f, 0.14f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.20f),
        &playBgBrush);

    ComPtr<ID2D1SolidColorBrush> iconBrush;
    dc->CreateSolidColorBrush(media.hasSession ? titleColor : artistColor, &iconBrush);

    auto drawTriangle = [&](D2D1_POINT_2F p1, D2D1_POINT_2F p2, D2D1_POINT_2F p3) {
        if (!iconBrush) {
            return;
        }
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(Context()->Graphics().D2DFactory()->CreatePathGeometry(&geo))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(&sink))) {
                sink->BeginFigure(p1, D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(p2);
                sink->AddLine(p3);
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                dc->FillGeometry(geo.Get(), iconBrush.Get());
            }
        }
    };

    constexpr TransportButton btns[3] = {
        TransportButton::Prev,
        TransportButton::PlayPause,
        TransportButton::Next
    };

    for (auto b : btns) {
        D2D1_RECT_F r = GetButtonRect(b);
        float cx = (r.left + r.right) * 0.5f;
        float cy = (r.top + r.bottom) * 0.5f;

        if (b == TransportButton::PlayPause && playBgBrush) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 15.0f, 15.0f), playBgBrush.Get());
        }
        if ((b == m_hoveredBtn || b == m_pressedBtn) && hoverBgBrush) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 15.0f, 15.0f), hoverBgBrush.Get());
        }

        if (!iconBrush) {
            continue;
        }

        if (b == TransportButton::Prev) {
            dc->FillRectangle(D2D1::RectF(cx - 6.0f, cy - 5.0f, cx - 4.2f, cy + 5.0f), iconBrush.Get());
            drawTriangle(D2D1::Point2F(cx - 3.5f, cy), D2D1::Point2F(cx + 5.5f, cy - 5.2f), D2D1::Point2F(cx + 5.5f, cy + 5.2f));
        } else if (b == TransportButton::Next) {
            dc->FillRectangle(D2D1::RectF(cx + 4.2f, cy - 5.0f, cx + 6.0f, cy + 5.0f), iconBrush.Get());
            drawTriangle(D2D1::Point2F(cx + 3.5f, cy), D2D1::Point2F(cx - 5.5f, cy - 5.2f), D2D1::Point2F(cx - 5.5f, cy + 5.2f));
        } else if (b == TransportButton::PlayPause) {
            if (media.isPlaying) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 4.5f, cy - 5.5f, cx - 1.5f, cy + 5.5f), 1.0f, 1.0f), iconBrush.Get());
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + 1.5f, cy - 5.5f, cx + 4.5f, cy + 5.5f), 1.0f, 1.0f), iconBrush.Get());
            } else {
                drawTriangle(D2D1::Point2F(cx - 3.5f, cy - 6.0f), D2D1::Point2F(cx + 6.0f, cy), D2D1::Point2F(cx - 3.5f, cy + 6.0f));
            }
        }
    }
}

} // namespace lg
