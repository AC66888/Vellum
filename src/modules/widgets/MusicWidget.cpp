#include "modules/widgets/MusicWidget.h"
#include "modules/control_center/AudioController.h"
#include "core/AppContext.h"
#include "core/MediaService.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace lg {

namespace {

std::wstring FormatMmSs(double seconds) {
    if (seconds < 0.0 || !std::isfinite(seconds)) {
        seconds = 0.0;
    }
    int total = static_cast<int>(std::floor(seconds + 0.5));
    int mins = total / 60;
    int secs = total % 60;
    wchar_t buf[16]{};
    swprintf_s(buf, L"%d:%02d", mins, secs);
    return buf;
}

D2D1_COLOR_F AdaptAccentColor(D2D1_COLOR_F c, bool useDarkInk) {
    if (useDarkInk) {
        // 亮玻璃上适当压深封面强调色，确保进度条与律动条清晰锐利
        float r = std::clamp(c.r * 0.62f, 0.08f, 0.52f);
        float g = std::clamp(c.g * 0.62f, 0.14f, 0.58f);
        float b = std::clamp(c.b * 0.68f, 0.22f, 0.78f);
        return D2D1::ColorF(r, g, b, 0.92f);
    }
    float r = std::clamp(c.r * 0.65f + 0.35f, 0.48f, 1.0f);
    float g = std::clamp(c.g * 0.65f + 0.35f, 0.48f, 1.0f);
    float b = std::clamp(c.b * 0.65f + 0.35f, 0.48f, 1.0f);
    return D2D1::ColorF(r, g, b, 0.96f);
}

float ApproachExp(float current, float target, float speed, float dt) {
    float k = 1.0f - std::exp(-speed * dt);
    float next = current + (target - current) * k;
    if (std::abs(target - next) < 0.002f) {
        return target;
    }
    return next;
}

} // namespace

MusicWidget::MusicWidget()
    : WidgetBase(316.0f, 116.0f, 24.0f) {}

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

    auto makeFmt = [&](const wchar_t* family, float size, DWRITE_FONT_WEIGHT weight,
                       DWRITE_TEXT_ALIGNMENT align, bool ellipsisTrim,
                       Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) -> bool {
        if (FAILED(dw->CreateTextFormat(
                family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &out))) {
            return false;
        }
        out->SetTextAlignment(align);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        if (ellipsisTrim) {
            DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
            Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
            if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(out.Get(), &ellipsis))) {
                out->SetTrimming(&trim, ellipsis.Get());
            }
        }
        return true;
    };

    if (!makeFmt(L"Segoe UI Variable Display", 14.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true, m_titleFormat) ||
        !makeFmt(L"Segoe UI Variable Text", 12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true, m_artistFormat) ||
        !makeFmt(L"Segoe UI Variable Text", 10.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, false, m_timeFormat)) {
        return false;
    }

    if (SUCCEEDED(dw->CreateTypography(&m_tabularTypography)) && m_tabularTypography) {
        DWRITE_FONT_FEATURE tnum{ DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1 };
        m_tabularTypography->AddFontFeature(tnum);
    }

    m_isFullscreen = Context()->IsFullscreen();
    m_showLyrics = Context()->ConfigMgr().Config().musicShowLyrics;
    m_playMorphT = Context()->Media().State().isPlaying ? 1.0f : 0.0f;
    m_eqOpacity = m_playMorphT;

    Context()->Media().AddListener(this, [this]() {
        EnsureAnimRunning();
        RenderNow();
    });

    if (OverlayHwnd() && !m_isFullscreen) {
        // 每 1.5s 轻量校准 SMTC 真实播放状态与时间线，确保网页/桌面播放器始终同步
        SetTimer(OverlayHwnd(), kTimerIdStateSync, 1500, nullptr);
    }
    EnsureAnimRunning();
    return true;
}

void MusicWidget::OnDestroyContent() {
    if (OverlayHwnd()) {
        KillTimer(OverlayHwnd(), kTimerIdAnimFrame);
        KillTimer(OverlayHwnd(), kTimerIdStateSync);
    }
    m_animActive = false;
    if (Context()) {
        Context()->Media().RemoveListener(this);
    }
    m_tabularTypography.Reset();
    m_timeFormat.Reset();
    m_artistFormat.Reset();
    m_titleFormat.Reset();
}

void MusicWidget::OnAppendContextMenu(HMENU hMenu) {
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING | (m_showLyrics ? MF_CHECKED : MF_UNCHECKED), kMenuIdToggleLyrics, L"显示实时歌词");
    if (m_onCycleLyricStyle) {
        std::wstring label = L"切换全屏歌词花体风格";
        if (m_getLyricStyleName) {
            std::wstring cur = m_getLyricStyleName();
            if (!cur.empty()) {
                label += L"（" + cur + L"）";
            }
        }
        AppendMenuW(hMenu, MF_STRING, kMenuIdCycleLyricStyle, label.c_str());
    }
    if (Context() && Context()->Media().SessionCount() > 1) {
        std::wstring label = L"切换并锁定媒体源";
        std::wstring cur = Context()->Media().CurrentSourceLabel();
        if (!cur.empty()) {
            label += L"（当前：" + cur + L"）";
        }
        AppendMenuW(hMenu, MF_STRING, kMenuIdSwitchSource, label.c_str());
    }
    if (Context() && Context()->Media().IsSessionPinned()) {
        AppendMenuW(hMenu, MF_STRING, kMenuIdUnlockSource, L"解除媒体源锁定（自动跟随前台）");
    }
    AppendMenuW(hMenu, MF_STRING, kMenuIdActivatePlayer, L"激活当前播放器窗口");
    AppendMenuW(hMenu, MF_STRING, kMenuIdRefetchLyrics, L"重新拉取当前歌曲歌词");
}

bool MusicWidget::OnContextMenuCommand(UINT cmd) {
    if (cmd == kMenuIdToggleLyrics) {
        m_showLyrics = !m_showLyrics;
        if (Context()) {
            Context()->ConfigMgr().Config().musicShowLyrics = m_showLyrics;
            Context()->ConfigMgr().Save();
        }
        RenderNow();
        return true;
    }
    if (cmd == kMenuIdCycleLyricStyle && m_onCycleLyricStyle) {
        m_onCycleLyricStyle();
        return true;
    }
    if (cmd == kMenuIdSwitchSource && Context()) {
        Context()->Media().CycleNextSession();
        RenderNow();
        return true;
    }
    if (cmd == kMenuIdUnlockSource && Context()) {
        Context()->Media().UnlockPinnedSession();
        RenderNow();
        return true;
    }
    if (cmd == kMenuIdActivatePlayer && Context()) {
        Context()->Media().ActivateCurrentPlayerWindow();
        return true;
    }
    if (cmd == kMenuIdRefetchLyrics && Context()) {
        Context()->Media().ForceRefetchLyrics();
        return true;
    }
    return false;
}

bool MusicWidget::OnCustomMessage(UINT msg, WPARAM wParam, LPARAM /*lParam*/, LRESULT& outResult) {
    if (msg == WM_MOUSEWHEEL) {
        const short delta = GET_WHEEL_DELTA_WPARAM(wParam);
        if (delta != 0 && Context()) {
            auto& audio = Context()->Audio();
            audio.SyncFromEndpoint();
            const float step = (delta > 0) ? 0.04f : -0.04f;
            const float nextVol = std::clamp(audio.Volume() + step, 0.0f, 1.0f);
            audio.SetVolume(nextVol);
            m_lastVolumeScalar = nextVol;
            m_volumeHudOpacity = 1.0f;
            m_volumeHudHoldSec = 1.25f;
            EnsureAnimRunning();
            RenderNow();
        }
        outResult = 0;
        return true;
    }
    return false;
}

void MusicWidget::EnsureAnimRunning() {
    if (!OverlayHwnd() || m_isFullscreen || m_animActive) {
        return;
    }
    m_lastTickMs = GetTickCount64();
    m_animActive = true;
    SetTimer(OverlayHwnd(), kTimerIdAnimFrame, 16, nullptr);
}

void MusicWidget::StopAnimIfIdle() {
    if (!m_animActive || !OverlayHwnd() || !Context()) {
        return;
    }
    const MediaState& media = Context()->Media().State();
    const float playTarget = media.isPlaying ? 1.0f : 0.0f;
    const float barTarget = (m_hoverProgress || m_seekingProgress) ? 1.0f : 0.0f;

    bool busy = media.isPlaying || m_seekingProgress || (m_rippleT < 1.0f) || (m_volumeHudOpacity > 0.005f);
    if (std::abs(m_playMorphT - playTarget) > 0.002f ||
        std::abs(m_eqOpacity - playTarget) > 0.002f ||
        std::abs(m_barHoverAnim - barTarget) > 0.002f) {
        busy = true;
    }
    for (int i = 0; i < 3; ++i) {
        float ht = (static_cast<int>(m_hoveredBtn) == i) ? 1.0f : 0.0f;
        float pt = (static_cast<int>(m_pressedBtn) == i) ? 1.0f : 0.0f;
        if (std::abs(m_hoverAnim[i] - ht) > 0.002f || std::abs(m_pressAnim[i] - pt) > 0.002f) {
            busy = true;
        }
    }

    if (!busy) {
        KillTimer(OverlayHwnd(), kTimerIdAnimFrame);
        m_animActive = false;
    }
}

void MusicWidget::StepAnimations(float dt) {
    if (!Context()) {
        return;
    }
    const MediaState& media = Context()->Media().State();
    const float playTarget = media.isPlaying ? 1.0f : 0.0f;
    const float barTarget = (m_hoverProgress || m_seekingProgress) ? 1.0f : 0.0f;

    for (int i = 0; i < 3; ++i) {
        float ht = (static_cast<int>(m_hoveredBtn) == i) ? 1.0f : 0.0f;
        float pt = (static_cast<int>(m_pressedBtn) == i) ? 1.0f : 0.0f;
        m_hoverAnim[i] = ApproachExp(m_hoverAnim[i], ht, 18.0f, dt);
        m_pressAnim[i] = ApproachExp(m_pressAnim[i], pt, 26.0f, dt);
    }

    m_barHoverAnim = ApproachExp(m_barHoverAnim, barTarget, 16.0f, dt);
    m_playMorphT = ApproachExp(m_playMorphT, playTarget, 18.0f, dt);
    m_eqOpacity = ApproachExp(m_eqOpacity, playTarget, 10.0f, dt);

    if (m_rippleT < 1.0f) {
        m_rippleT = std::min(1.0f, m_rippleT + dt / 0.34f);
    }
    if (m_volumeHudHoldSec > 0.0f) {
        m_volumeHudHoldSec = std::max(0.0f, m_volumeHudHoldSec - dt);
    } else if (m_volumeHudOpacity > 0.0f) {
        m_volumeHudOpacity = std::max(0.0f, m_volumeHudOpacity - dt * 3.0f);
    }
    if (media.isPlaying || m_eqOpacity > 0.01f) {
        m_phaseSec += dt;
        if (m_phaseSec > 1000.0f) {
            m_phaseSec -= 1000.0f;
        }
    }
}

void MusicWidget::OnWidgetTimer(UINT_PTR timerId) {
    if (timerId == kTimerIdAnimFrame) {
        uint64_t nowMs = GetTickCount64();
        float dt = (m_lastTickMs > 0)
            ? std::clamp(static_cast<float>(nowMs - m_lastTickMs) / 1000.0f, 0.004f, 0.05f)
            : 0.016f;
        m_lastTickMs = nowMs;
        StepAnimations(dt);
        RenderNow();
        StopAnimIfIdle();
    } else if (timerId == kTimerIdStateSync) {
        if (Context() && !m_isFullscreen) {
            Context()->Media().PollSessionState();
        }
    }
}

void MusicWidget::OnFullscreenStateChanged(bool isFullscreen) {
    m_isFullscreen = isFullscreen;
    if (!OverlayHwnd()) {
        return;
    }
    if (isFullscreen) {
        KillTimer(OverlayHwnd(), kTimerIdAnimFrame);
        KillTimer(OverlayHwnd(), kTimerIdStateSync);
        m_animActive = false;
    } else {
        SetTimer(OverlayHwnd(), kTimerIdStateSync, 1500, nullptr);
        EnsureAnimRunning();
    }
}

D2D1_RECT_F MusicWidget::GetProgressBarRect() const {
    return D2D1::RectF(114.0f, 59.0f, WidthDip() - 18.0f, 62.5f);
}

D2D1_RECT_F MusicWidget::GetProgressHitRect() const {
    return D2D1::RectF(110.0f, 51.0f, WidthDip() - 14.0f, 70.0f);
}

double MusicWidget::ProgressRatioFromX(float dipX) const {
    const D2D1_RECT_F bar = GetProgressBarRect();
    const float w = std::max(bar.right - bar.left, 1.0f);
    return std::clamp(static_cast<double>((dipX - bar.left) / w), 0.0, 1.0);
}

D2D1_RECT_F MusicWidget::GetButtonRect(TransportButton btn) const {
    const float centerX = (114.0f + (WidthDip() - 18.0f)) * 0.5f;
    const float cy = 85.0f;
    switch (btn) {
    case TransportButton::Prev:
        return D2D1::RectF(centerX - 48.0f - 16.0f, cy - 16.0f, centerX - 48.0f + 16.0f, cy + 16.0f);
    case TransportButton::PlayPause:
        return D2D1::RectF(centerX - 17.0f, cy - 17.0f, centerX + 17.0f, cy + 17.0f);
    case TransportButton::Next:
        return D2D1::RectF(centerX + 48.0f - 16.0f, cy - 16.0f, centerX + 48.0f + 16.0f, cy + 16.0f);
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
    // 点击专辑封面：单击在多源下切换播放器，双击激活对应播放器窗口
    if (Context() && dipX >= 16.0f && dipX <= 100.0f && dipY >= 16.0f && dipY <= 100.0f) {
        m_pressedCover = true;
        return true;
    }

    if (Context()) {
        const MediaState& media = Context()->Media().State();
        if (media.hasTimeline && media.durationSec > 0.5) {
            D2D1_RECT_F hit = GetProgressHitRect();
            if (dipX >= hit.left && dipX <= hit.right && dipY >= hit.top && dipY <= hit.bottom) {
                m_seekingProgress = true;
                m_seekRatio = ProgressRatioFromX(dipX);
                if (OverlayHwnd()) {
                    SetCapture(OverlayHwnd());
                }
                EnsureAnimRunning();
                RenderNow();
                return true;
            }
        }
    }

    TransportButton hit = HitTestButton(dipX, dipY);
    if (hit != TransportButton::None) {
        m_pressedBtn = hit;
        EnsureAnimRunning();
        RenderNow();
        return true;
    }
    return false;
}

void MusicWidget::OnPointerMove(float dipX, float dipY) {
    if (m_seekingProgress) {
        m_seekRatio = ProgressRatioFromX(dipX);
        RenderNow();
        return;
    }

    bool dirty = false;
    if (Context()) {
        const MediaState& media = Context()->Media().State();
        bool onBar = false;
        if (media.hasTimeline && media.durationSec > 0.5) {
            D2D1_RECT_F hit = GetProgressHitRect();
            onBar = (dipX >= hit.left && dipX <= hit.right && dipY >= hit.top && dipY <= hit.bottom);
        }
        if (onBar != m_hoverProgress) {
            m_hoverProgress = onBar;
            dirty = true;
        }
    }

    TransportButton hit = HitTestButton(dipX, dipY);
    if (hit != m_hoveredBtn) {
        m_hoveredBtn = hit;
        dirty = true;
    }
    if (dirty) {
        EnsureAnimRunning();
        RenderNow();
    }
}

void MusicWidget::OnPointerLeave() {
    if (m_seekingProgress) {
        return;
    }
    if (m_hoveredBtn != TransportButton::None || m_pressedBtn != TransportButton::None || m_hoverProgress) {
        m_hoveredBtn = TransportButton::None;
        m_pressedBtn = TransportButton::None;
        m_hoverProgress = false;
        EnsureAnimRunning();
        RenderNow();
    }
}

void MusicWidget::OnPointerUp(float dipX, float dipY) {
    if (m_pressedCover) {
        m_pressedCover = false;
        if (Context() && dipX >= 16.0f && dipX <= 100.0f && dipY >= 16.0f && dipY <= 100.0f) {
            const ULONGLONG now = GetTickCount64();
            if (m_lastCoverClickMs != 0 && (now - m_lastCoverClickMs) <= 420) {
                m_lastCoverClickMs = 0;
                Context()->Media().ActivateCurrentPlayerWindow();
            } else {
                m_lastCoverClickMs = now;
                if (Context()->Media().SessionCount() > 1) {
                    Context()->Media().CycleNextSession();
                } else {
                    Context()->Media().ActivateCurrentPlayerWindow();
                }
            }
            RenderNow();
        }
        return;
    }

    if (m_seekingProgress) {
        m_seekingProgress = false;
        ReleaseCapture();
        if (Context()) {
            const MediaState& media = Context()->Media().State();
            if (media.hasTimeline && media.durationSec > 0.5) {
                double ratio = ProgressRatioFromX(dipX);
                Context()->Media().SeekToSeconds(ratio * media.durationSec);
            }
        }
        EnsureAnimRunning();
        RenderNow();
        return;
    }

    if (m_pressedBtn != TransportButton::None) {
        TransportButton released = HitTestButton(dipX, dipY);
        TransportButton active = m_pressedBtn;
        m_pressedBtn = TransportButton::None;
        if (released == active) {
            m_rippleBtn = active;
            m_rippleT = 0.0f;
            TriggerTransportAction(active);
        }
        EnsureAnimRunning();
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

void MusicWidget::OnDrawContent(ID2D1DeviceContext* dc, float widthDip, float /*heightDip*/, bool useDarkInk) {
    using Microsoft::WRL::ComPtr;
    if (!Context() || !dc) {
        return;
    }
    ID2D1Factory1* factory = Context()->Graphics().D2DFactory();
    IDWriteFactory* dw = Context()->Graphics().DWriteFactory();
    if (!factory || !dw) {
        return;
    }

    const MediaState& media = Context()->Media().State();

    // 1. 左侧专辑封面（84x84，外边距 16，嵌套圆角 14）
    const D2D1_RECT_F coverRect = D2D1::RectF(16.0f, 16.0f, 100.0f, 100.0f);
    const D2D1_ROUNDED_RECT coverRounded = D2D1::RoundedRect(coverRect, 14.0f, 14.0f);

    if (media.coverBitmap) {
        ComPtr<ID2D1RoundedRectangleGeometry> clipGeom;
        if (SUCCEEDED(factory->CreateRoundedRectangleGeometry(coverRounded, &clipGeom))) {
            ComPtr<ID2D1Layer> layer;
            if (SUCCEEDED(dc->CreateLayer(&layer))) {
                dc->PushLayer(D2D1::LayerParameters(coverRect, clipGeom.Get()), layer.Get());
                dc->DrawBitmap(media.coverBitmap, coverRect, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                dc->PopLayer();
            }
        }
    } else {
        // 晶莹清透玻璃底座 + 对称双八分音符
        D2D1_GRADIENT_STOP bgStops[2]{};
        if (useDarkInk) {
            bgStops[0] = { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.36f) };
            bgStops[1] = { 1.0f, D2D1::ColorF(0.84f, 0.90f, 0.98f, 0.22f) };
        } else {
            bgStops[0] = { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f) };
            bgStops[1] = { 1.0f, D2D1::ColorF(0.65f, 0.78f, 0.96f, 0.08f) };
        }
        ComPtr<ID2D1GradientStopCollection> bgCol;
        if (SUCCEEDED(dc->CreateGradientStopCollection(bgStops, 2, &bgCol))) {
            ComPtr<ID2D1LinearGradientBrush> bgBr;
            if (SUCCEEDED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(coverRect.left, coverRect.top),
                        D2D1::Point2F(coverRect.right, coverRect.bottom)),
                    bgCol.Get(), &bgBr))) {
                dc->FillRoundedRectangle(coverRounded, bgBr.Get());
            }
        }

        ComPtr<ID2D1SolidColorBrush> noteBrush;
        dc->CreateSolidColorBrush(
            useDarkInk ? D2D1::ColorF(0.10f, 0.18f, 0.32f, 0.68f) : D2D1::ColorF(0.95f, 0.97f, 1.0f, 0.76f),
            &noteBrush);
        if (noteBrush) {
            ComPtr<ID2D1StrokeStyle> roundStroke;
            D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
                D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
            factory->CreateStrokeStyle(sp, nullptr, 0, &roundStroke);

            dc->DrawLine(D2D1::Point2F(51.5f, 67.5f), D2D1::Point2F(51.5f, 46.5f), noteBrush.Get(), 2.2f, roundStroke.Get());
            dc->DrawLine(D2D1::Point2F(69.5f, 64.5f), D2D1::Point2F(69.5f, 43.5f), noteBrush.Get(), 2.2f, roundStroke.Get());

            ComPtr<ID2D1PathGeometry> beam;
            if (SUCCEEDED(factory->CreatePathGeometry(&beam))) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(beam->Open(&sink))) {
                    sink->BeginFigure(D2D1::Point2F(50.4f, 45.2f), D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddLine(D2D1::Point2F(70.6f, 42.2f));
                    sink->AddLine(D2D1::Point2F(70.6f, 46.4f));
                    sink->AddLine(D2D1::Point2F(50.4f, 49.4f));
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    sink->Close();
                    dc->FillGeometry(beam.Get(), noteBrush.Get());
                }
            }

            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(47.2f, 68.2f), 5.2f, 3.9f), noteBrush.Get());
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(65.2f, 65.2f), 5.2f, 3.9f), noteBrush.Get());
        }
    }

    // 封面极细高光描边
    ComPtr<ID2D1SolidColorBrush> coverBorderBrush;
    dc->CreateSolidColorBrush(
        useDarkInk ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.65f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.28f),
        &coverBorderBrush);
    if (coverBorderBrush) {
        dc->DrawRoundedRectangle(coverRounded, coverBorderBrush.Get(), 0.95f);
    }

    // 滚轮调节系统音量时的浮现 HUD 胶囊（叠在封面底部，1.25s 后丝滑淡出）
    if (m_volumeHudOpacity > 0.01f) {
        const D2D1_RECT_F hudR = D2D1::RectF(22.0f, 74.0f, 94.0f, 94.0f);
        const D2D1_ROUNDED_RECT hudRR = D2D1::RoundedRect(hudR, 10.0f, 10.0f);
        ComPtr<ID2D1SolidColorBrush> hudBg, hudTxt;
        dc->CreateSolidColorBrush(D2D1::ColorF(0.06f, 0.10f, 0.18f, 0.72f * m_volumeHudOpacity), &hudBg);
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f * m_volumeHudOpacity), &hudTxt);
        if (hudBg) {
            dc->FillRoundedRectangle(hudRR, hudBg.Get());
        }
        if (m_timeFormat && hudTxt) {
            wchar_t vBuf[24]{};
            swprintf_s(vBuf, L"音量 %d%%", static_cast<int>(std::lround(m_lastVolumeScalar * 100.0f)));
            ComPtr<IDWriteTextLayout> vl;
            if (SUCCEEDED(dw->CreateTextLayout(vBuf, static_cast<UINT32>(wcslen(vBuf)), m_timeFormat.Get(), 72.0f, 20.0f, &vl))) {
                vl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                dc->DrawTextLayout(D2D1::Point2F(hudR.left, hudR.top), vl.Get(), hudTxt.Get());
            }
        }
    }

    // 2. 自适应墨色：标题、艺术家、时间
    ComPtr<ID2D1SolidColorBrush> underBrush;
    ComPtr<ID2D1SolidColorBrush> titleBrush;
    ComPtr<ID2D1SolidColorBrush> artistBrush;
    ComPtr<ID2D1SolidColorBrush> mutedBrush;
    if (useDarkInk) {
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.45f), &underBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.06f, 0.11f, 0.19f, 0.92f), &titleBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.11f, 0.18f, 0.29f, 0.72f), &artistBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.14f, 0.22f, 0.34f, 0.58f), &mutedBrush);
    } else {
        dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.24f), &underBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f), &titleBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.90f, 0.94f, 1.0f, 0.78f), &artistBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.86f, 0.92f, 1.0f, 0.58f), &mutedBrush);
    }

    const float rightLimit = widthDip - 18.0f;
    const float eqReserve = (m_eqOpacity > 0.02f) ? 22.0f : 0.0f;

    if (m_titleFormat && titleBrush) {
        D2D1_RECT_F titleRect = D2D1::RectF(114.0f, 14.0f, rightLimit - eqReserve, 35.0f);
        if (underBrush) {
            dc->DrawTextW(media.title.c_str(), static_cast<UINT32>(media.title.size()), m_titleFormat.Get(),
                          D2D1::RectF(titleRect.left, titleRect.top + 0.9f, titleRect.right, titleRect.bottom + 0.9f),
                          underBrush.Get());
        }
        dc->DrawTextW(media.title.c_str(), static_cast<UINT32>(media.title.size()), m_titleFormat.Get(), titleRect, titleBrush.Get());
    }
    if (m_artistFormat && artistBrush) {
        std::wstring subText = media.artist;
        bool showingLyric = false;
        if (m_showLyrics && Context()->Media().HasLyrics() && media.hasTimeline) {
            std::wstring lyricLine;
            double nextSec = -1.0;
            if (Context()->Media().GetCurrentLyric(Context()->Media().CurrentPositionSec(), lyricLine, nextSec) && !lyricLine.empty()) {
                subText = std::move(lyricLine);
                showingLyric = true;
            }
        }
        D2D1_RECT_F artistRect = D2D1::RectF(114.0f, 34.0f, rightLimit, 52.0f);
        if (showingLyric) {
            ComPtr<ID2D1SolidColorBrush> lyricBr;
            D2D1_COLOR_F lc = media.hasCoverAccent
                ? AdaptAccentColor(media.coverAccent, useDarkInk)
                : (useDarkInk ? D2D1::ColorF(0.08f, 0.22f, 0.42f, 0.88f) : D2D1::ColorF(0.86f, 0.94f, 1.0f, 0.92f));
            dc->CreateSolidColorBrush(lc, &lyricBr);
            dc->DrawTextW(subText.c_str(), static_cast<UINT32>(subText.size()), m_artistFormat.Get(), artistRect,
                          lyricBr ? lyricBr.Get() : artistBrush.Get());
        } else {
            dc->DrawTextW(subText.c_str(), static_cast<UINT32>(subText.size()), m_artistFormat.Get(), artistRect, artistBrush.Get());
        }
    }

    // 2.5 右上角实时音频律动柱（播放时平滑起伏，暂停时优雅收隐）
    D2D1_COLOR_F accentCol = media.hasCoverAccent
        ? AdaptAccentColor(media.coverAccent, useDarkInk)
        : (useDarkInk ? D2D1::ColorF(0.10f, 0.24f, 0.44f, 0.88f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.94f));
    if (m_eqOpacity > 0.02f) {
        D2D1_COLOR_F eqCol = accentCol;
        eqCol.a *= m_eqOpacity;
        ComPtr<ID2D1SolidColorBrush> eqBrush;
        dc->CreateSolidColorBrush(eqCol, &eqBrush);
        if (eqBrush) {
            constexpr float kFreq[3] = { 5.2f, 7.1f, 6.0f };
            constexpr float kPhase[3] = { 0.0f, 1.9f, 3.6f };
            const float baseBottom = 31.0f;
            for (int i = 0; i < 3; ++i) {
                float wave = 0.5f + 0.5f * std::sin(m_phaseSec * kFreq[i] + kPhase[i]);
                float h = (3.5f + 9.5f * wave) * m_eqOpacity;
                float x = rightLimit - 14.0f + static_cast<float>(i) * 5.0f;
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(x, baseBottom - h, x + 2.6f, baseBottom), 1.3f, 1.3f),
                    eqBrush.Get());
            }
        }
    }

    // 3. 中部进度条（60fps 平滑推进 + 悬停增粗弹出滑块；无时长流在播放时展示流光轨道）
    const bool hasTimeline = media.hasTimeline && media.durationSec > 0.5;
    const D2D1_RECT_F barRect = GetProgressBarRect();
    const float barCenterY = (barRect.top + barRect.bottom) * 0.5f;

    if (hasTimeline) {
        const double curPos = m_seekingProgress
            ? (m_seekRatio * media.durationSec)
            : std::clamp(Context()->Media().CurrentPositionSec(), 0.0, media.durationSec);
        const double ratio = std::clamp(curPos / media.durationSec, 0.0, 1.0);
        const float halfH = 1.75f + 0.65f * m_barHoverAnim;

        D2D1_RECT_F trackR = D2D1::RectF(barRect.left, barCenterY - halfH, barRect.right, barCenterY + halfH);
        ComPtr<ID2D1SolidColorBrush> trackBrush;
        dc->CreateSolidColorBrush(
            useDarkInk ? D2D1::ColorF(0.08f, 0.16f, 0.28f, 0.15f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.20f),
            &trackBrush);
        if (trackBrush) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(trackR, halfH, halfH), trackBrush.Get());
        }

        const float fillRight = trackR.left + static_cast<float>(ratio) * (trackR.right - trackR.left);
        if (fillRight > trackR.left + 0.5f) {
            ComPtr<ID2D1SolidColorBrush> fillBrush;
            dc->CreateSolidColorBrush(accentCol, &fillBrush);
            if (fillBrush) {
                D2D1_RECT_F fillR = D2D1::RectF(trackR.left, trackR.top, fillRight, trackR.bottom);
                dc->FillRoundedRectangle(D2D1::RoundedRect(fillR, halfH, halfH), fillBrush.Get());
            }
        }

        if (m_barHoverAnim > 0.02f) {
            ComPtr<ID2D1SolidColorBrush> knobBrush;
            dc->CreateSolidColorBrush(
                useDarkInk ? D2D1::ColorF(0.08f, 0.16f, 0.28f, 0.94f * m_barHoverAnim)
                           : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f * m_barHoverAnim),
                &knobBrush);
            if (knobBrush) {
                float r = 4.2f * m_barHoverAnim;
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(fillRight, barCenterY), r, r), knobBrush.Get());
            }
        }

        if (m_timeFormat && mutedBrush) {
            std::wstring curStr = FormatMmSs(curPos);
            std::wstring durStr = FormatMmSs(media.durationSec);

            ComPtr<IDWriteTextLayout> leftLayout;
            if (SUCCEEDED(dw->CreateTextLayout(curStr.c_str(), static_cast<UINT32>(curStr.size()), m_timeFormat.Get(), 42.0f, 18.0f, &leftLayout))) {
                if (m_tabularTypography) {
                    leftLayout->SetTypography(m_tabularTypography.Get(), DWRITE_TEXT_RANGE{ 0, static_cast<UINT32>(curStr.size()) });
                }
                dc->DrawTextLayout(D2D1::Point2F(114.0f, 76.0f), leftLayout.Get(), mutedBrush.Get());
            }

            ComPtr<IDWriteTextLayout> rightLayout;
            if (SUCCEEDED(dw->CreateTextLayout(durStr.c_str(), static_cast<UINT32>(durStr.size()), m_timeFormat.Get(), 42.0f, 18.0f, &rightLayout))) {
                rightLayout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                if (m_tabularTypography) {
                    rightLayout->SetTypography(m_tabularTypography.Get(), DWRITE_TEXT_RANGE{ 0, static_cast<UINT32>(durStr.size()) });
                }
                dc->DrawTextLayout(D2D1::Point2F(rightLimit - 42.0f, 76.0f), rightLayout.Get(), mutedBrush.Get());
            }
        }
    } else {
        // 无时长流媒体（如抖音/直播流）：基础细轨道 + 播放时的柔和流光段
        const float halfH = 1.4f;
        D2D1_RECT_F trackR = D2D1::RectF(barRect.left, barCenterY - halfH, barRect.right, barCenterY + halfH);
        ComPtr<ID2D1SolidColorBrush> trackBrush;
        dc->CreateSolidColorBrush(
            useDarkInk ? D2D1::ColorF(0.08f, 0.16f, 0.28f, 0.13f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f),
            &trackBrush);
        if (trackBrush) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(trackR, halfH, halfH), trackBrush.Get());
        }

        if (m_eqOpacity > 0.02f) {
            const float trackW = trackR.right - trackR.left;
            const float segW = trackW * 0.34f;
            float t = std::fmod(m_phaseSec * 0.42f, 1.0f);
            float segStart = trackR.left + t * (trackW + segW) - segW;
            float segLeft = std::max(trackR.left, segStart);
            float segRight = std::min(trackR.right, segStart + segW);
            if (segRight > segLeft + 1.0f) {
                D2D1_COLOR_F glowCol = accentCol;
                glowCol.a *= 0.85f * m_eqOpacity;
                ComPtr<ID2D1SolidColorBrush> glowBr;
                dc->CreateSolidColorBrush(glowCol, &glowBr);
                if (glowBr) {
                    dc->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(segLeft, trackR.top, segRight, trackR.bottom), halfH, halfH),
                        glowBr.Get());
                }
            }
        }
    }

    // 4. 底部对称传输控制按钮 + 平滑悬停/按下/水波纹/播放形态过渡
    auto drawTriangle = [&](D2D1_POINT_2F p1, D2D1_POINT_2F p2, D2D1_POINT_2F p3, ID2D1Brush* br) {
        if (!br) return;
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(factory->CreatePathGeometry(&geo))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(&sink))) {
                sink->BeginFigure(p1, D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(p2);
                sink->AddLine(p3);
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                dc->FillGeometry(geo.Get(), br);
            }
        }
    };

    constexpr TransportButton btns[3] = {
        TransportButton::Prev,
        TransportButton::PlayPause,
        TransportButton::Next
    };

    for (int idx = 0; idx < 3; ++idx) {
        TransportButton b = btns[idx];
        D2D1_RECT_F r = GetButtonRect(b);
        float cx = (r.left + r.right) * 0.5f;
        float cy = (r.top + r.bottom) * 0.5f;
        float ht = m_hoverAnim[idx];
        float pt = m_pressAnim[idx];
        float scale = 1.0f + 0.04f * ht - 0.11f * pt;

        // 点击光环水波纹
        if (m_rippleBtn == b && m_rippleT < 1.0f) {
            float ease = 1.0f - (1.0f - m_rippleT) * (1.0f - m_rippleT);
            float rad = 14.0f + 13.0f * ease;
            float a = (1.0f - m_rippleT) * (useDarkInk ? 0.32f : 0.40f);
            ComPtr<ID2D1SolidColorBrush> ripBr;
            dc->CreateSolidColorBrush(
                useDarkInk ? D2D1::ColorF(0.10f, 0.22f, 0.40f, a) : D2D1::ColorF(1.0f, 1.0f, 1.0f, a),
                &ripBr);
            if (ripBr) {
                dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), ripBr.Get(), 1.6f * (1.0f - 0.5f * m_rippleT));
            }
        }

        if (b == TransportButton::PlayPause) {
            float rad = 16.5f * scale;
            ComPtr<ID2D1SolidColorBrush> playBgBrush;
            ComPtr<ID2D1SolidColorBrush> playBorderBrush;
            if (useDarkInk) {
                dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.46f + 0.22f * ht + 0.12f * pt), &playBgBrush);
                dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.82f), &playBorderBrush);
            } else {
                dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f + 0.14f * ht + 0.10f * pt), &playBgBrush);
                dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.36f + 0.16f * ht), &playBorderBrush);
            }
            if (playBgBrush) {
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), playBgBrush.Get());
            }
            if (playBorderBrush) {
                dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), playBorderBrush.Get(), 0.95f);
            }

            const float baseAlpha = media.hasSession ? 0.94f : 0.58f;
            // 播放三角（随 m_playMorphT 从 1→0 平滑淡出缩小）
            float playA = (1.0f - m_playMorphT) * baseAlpha;
            if (playA > 0.02f) {
                float ps = scale * (0.76f + 0.24f * (1.0f - m_playMorphT));
                ComPtr<ID2D1SolidColorBrush> br;
                dc->CreateSolidColorBrush(
                    useDarkInk ? D2D1::ColorF(0.06f, 0.12f, 0.22f, playA) : D2D1::ColorF(1.0f, 1.0f, 1.0f, playA),
                    &br);
                drawTriangle(
                    D2D1::Point2F(cx - 3.2f * ps, cy - 5.8f * ps),
                    D2D1::Point2F(cx + 6.4f * ps, cy),
                    D2D1::Point2F(cx - 3.2f * ps, cy + 5.8f * ps),
                    br.Get());
            }
            // 暂停双杠（随 m_playMorphT 从 0→1 平滑淡入放大）
            float pauseA = m_playMorphT * baseAlpha;
            if (pauseA > 0.02f) {
                float ps = scale * (0.76f + 0.24f * m_playMorphT);
                ComPtr<ID2D1SolidColorBrush> br;
                dc->CreateSolidColorBrush(
                    useDarkInk ? D2D1::ColorF(0.06f, 0.12f, 0.22f, pauseA) : D2D1::ColorF(1.0f, 1.0f, 1.0f, pauseA),
                    &br);
                if (br) {
                    dc->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(cx - 4.4f * ps, cy - 5.6f * ps, cx - 1.4f * ps, cy + 5.6f * ps), 1.3f, 1.3f),
                        br.Get());
                    dc->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(cx + 1.4f * ps, cy - 5.6f * ps, cx + 4.4f * ps, cy + 5.6f * ps), 1.3f, 1.3f),
                        br.Get());
                }
            }
        } else {
            float bgAlpha = 0.28f * ht + 0.18f * pt;
            if (bgAlpha > 0.01f) {
                ComPtr<ID2D1SolidColorBrush> bgBr;
                dc->CreateSolidColorBrush(
                    useDarkInk ? D2D1::ColorF(1.0f, 1.0f, 1.0f, bgAlpha * 1.4f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, bgAlpha * 0.65f),
                    &bgBr);
                if (bgBr) {
                    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 14.5f * scale, 14.5f * scale), bgBr.Get());
                }
            }

            float iconAlpha = (media.hasSession ? 0.78f : 0.46f) + 0.20f * ht;
            ComPtr<ID2D1SolidColorBrush> br;
            dc->CreateSolidColorBrush(
                useDarkInk ? D2D1::ColorF(0.08f, 0.15f, 0.26f, iconAlpha) : D2D1::ColorF(0.95f, 0.98f, 1.0f, iconAlpha),
                &br);
            if (!br) continue;

            if (b == TransportButton::Prev) {
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(cx - 6.2f * scale, cy - 5.0f * scale, cx - 4.3f * scale, cy + 5.0f * scale), 0.9f, 0.9f),
                    br.Get());
                drawTriangle(
                    D2D1::Point2F(cx - 3.6f * scale, cy),
                    D2D1::Point2F(cx + 5.4f * scale, cy - 5.2f * scale),
                    D2D1::Point2F(cx + 5.4f * scale, cy + 5.2f * scale),
                    br.Get());
            } else if (b == TransportButton::Next) {
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(cx + 4.3f * scale, cy - 5.0f * scale, cx + 6.2f * scale, cy + 5.0f * scale), 0.9f, 0.9f),
                    br.Get());
                drawTriangle(
                    D2D1::Point2F(cx + 3.6f * scale, cy),
                    D2D1::Point2F(cx - 5.4f * scale, cy - 5.2f * scale),
                    D2D1::Point2F(cx - 5.4f * scale, cy + 5.2f * scale),
                    br.Get());
            }
        }
    }
}

} // namespace lg
