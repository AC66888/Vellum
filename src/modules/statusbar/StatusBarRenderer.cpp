#include "modules/statusbar/StatusBarInternal.h"

namespace lg {
using namespace statusbar_internal;

void StatusBarModule::DrawBarClock(float dipW, float dipH, float padDip) {
    (void)dipW;
    (void)dipH;
    (void)padDip;
    using Microsoft::WRL::ComPtr;
    if (!m_d2dContext || !m_ctx) {
        return;
    }

    // 时间：13px SemiBold，等宽数字；日期：10px，白 70%
    if (!m_barClockFormat) {
        HRESULT hr = m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
            L"Segoe UI", nullptr,
            DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            14.0f, L"zh-CN", &m_barClockFormat);
        if (FAILED(hr)) {
            m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
                L"Microsoft YaHei UI", nullptr,
                DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                14.0f, L"zh-CN", &m_barClockFormat);
        }
        if (m_barClockFormat) {
            m_barClockFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);   // 时钟岛内严格居中
            m_barClockFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            // Segoe UI 数字天然等宽，跳秒时不会左右抖
        }
    }
    if (!m_barDateFormat) {
        HRESULT hr = m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
            L"Segoe UI", nullptr,
            DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            11.0f, L"zh-CN", &m_barDateFormat);
        if (FAILED(hr)) {
            m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
                L"Microsoft YaHei UI", nullptr,
                DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                11.0f, L"zh-CN", &m_barDateFormat);
        }
        if (m_barDateFormat) {
            m_barDateFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_barDateFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    if (!m_barClockFormat) {
        return;
    }

    SYSTEMTIME lt{};
    GetLocalTime(&lt);
    wchar_t clock[32]{};
    swprintf_s(clock, L"%02d:%02d", lt.wHour, lt.wMinute);
    wchar_t dateStr[32]{};
    swprintf_s(dateStr, L"%d/%d/%d", lt.wYear, lt.wMonth, lt.wDay);

    const float midY = (m_rightPillLocal.top + m_rightPillLocal.bottom) * 0.5f;

    // 行距 2px：时间在上、日期在下，整体在胶囊里居中
    const float timeH = 17.0f;
    const float dateH = 13.0f;
    const float totalH = timeH + 2.0f + dateH;
    const float top = midY - totalH * 0.5f;

    const D2D1_RECT_F boxTime = D2D1::RectF(m_clockPillLocal.left, top, m_clockPillLocal.right, top + timeH);
    const D2D1_RECT_F boxDate = D2D1::RectF(m_clockPillLocal.left, top + timeH + 2.0f, m_clockPillLocal.right, top + totalH);

    const ThemePalette pal = m_ctx->CurrentThemePalette();

    // 仅在深色/透明主题下垫轻微暗影；浅色磨砂主题保持干净锐利
    if (!pal.isLight) {
        ComPtr<ID2D1SolidColorBrush> shadow;
        if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(
                D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.45f), &shadow))) {
            const D2D1_RECT_F shR1 = D2D1::RectF(boxTime.left, boxTime.top + 1.0f,
                                                 boxTime.right, boxTime.bottom + 1.0f);
            m_d2dContext->DrawTextW(clock, static_cast<UINT32>(wcslen(clock)),
                                    m_barClockFormat.Get(), shR1, shadow.Get());
            if (m_barDateFormat) {
                const D2D1_RECT_F shR2 = D2D1::RectF(boxDate.left, boxDate.top + 1.0f,
                                                     boxDate.right, boxDate.bottom + 1.0f);
                m_d2dContext->DrawTextW(dateStr, static_cast<UINT32>(wcslen(dateStr)),
                                        m_barDateFormat.Get(), shR2, shadow.Get());
            }
        }
    }

    ComPtr<ID2D1SolidColorBrush> priBr;
    if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(pal.textPrimary, &priBr))) {
        m_d2dContext->DrawTextW(clock, static_cast<UINT32>(wcslen(clock)),
                                m_barClockFormat.Get(), boxTime, priBr.Get());
    }
    ComPtr<ID2D1SolidColorBrush> secBr;
    if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(pal.textSecondary, &secBr))) {
        if (m_barDateFormat) {
            m_d2dContext->DrawTextW(dateStr, static_cast<UINT32>(wcslen(dateStr)),
                                    m_barDateFormat.Get(), boxDate, secBr.Get());
        }
    }
}

void StatusBarModule::SampleSystemMetrics() {
    const ULONGLONG now = GetTickCount64();
    if (m_lastMetricSampleMs != 0 && (now - m_lastMetricSampleMs) < 1000) {
        return;
    }
    m_lastMetricSampleMs = now;

    FILETIME idleFt{}, kernelFt{}, userFt{};
    if (GetSystemTimes(&idleFt, &kernelFt, &userFt)) {
        auto toU64 = [](const FILETIME& ft) -> ULONGLONG {
            return (static_cast<ULONGLONG>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        };
        const ULONGLONG idle = toU64(idleFt);
        const ULONGLONG kernel = toU64(kernelFt);
        const ULONGLONG user = toU64(userFt);
        if (m_prevKernelTime != 0 || m_prevUserTime != 0) {
            const ULONGLONG dIdle = (idle >= m_prevIdleTime) ? (idle - m_prevIdleTime) : 0;
            const ULONGLONG dTotal = (kernel - m_prevKernelTime) + (user - m_prevUserTime);
            if (dTotal > 0) {
                const int pct = static_cast<int>(((dTotal - std::min(dIdle, dTotal)) * 100ULL) / dTotal);
                m_cpuPercent = std::clamp(pct, 0, 99);
            }
        }
        m_prevIdleTime = idle;
        m_prevKernelTime = kernel;
        m_prevUserTime = user;
    }

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        m_ramPercent = std::clamp(static_cast<int>(ms.dwMemoryLoad), 0, 99);
    }
}

void StatusBarModule::DrawUnifiedSegments() {
    if (!m_d2dContext || !m_ctx) {
        return;
    }
    using Microsoft::WRL::ComPtr;
    SampleSystemMetrics();

    const ThemePalette pal = m_ctx->CurrentThemePalette();

    if (!m_unifiedSmallFmt && m_ctx->Graphics().DWriteFactory()) {
        m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            11.5f, L"zh-CN", &m_unifiedSmallFmt);
        if (m_unifiedSmallFmt) {
            m_unifiedSmallFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            m_unifiedSmallFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{};
            trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
            ComPtr<IDWriteInlineObject> ell;
            if (SUCCEEDED(m_ctx->Graphics().DWriteFactory()->CreateEllipsisTrimmingSign(m_unifiedSmallFmt.Get(), &ell))) {
                m_unifiedSmallFmt->SetTrimming(&trim, ell.Get());
            }
        }
    }
    if (!m_unifiedSubFmt && m_ctx->Graphics().DWriteFactory()) {
        m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            10.0f, L"zh-CN", &m_unifiedSubFmt);
        if (m_unifiedSubFmt) {
            m_unifiedSubFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            m_unifiedSubFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{};
            trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
            ComPtr<IDWriteInlineObject> ell;
            if (SUCCEEDED(m_ctx->Graphics().DWriteFactory()->CreateEllipsisTrimmingSign(m_unifiedSubFmt.Get(), &ell))) {
                m_unifiedSubFmt->SetTrimming(&trim, ell.Get());
            }
        }
    }

    ComPtr<ID2D1SolidColorBrush> priBr, secBr, pillBg, pillStroke, hovBr, accentBr;
    m_d2dContext->CreateSolidColorBrush(pal.textPrimary, &priBr);
    m_d2dContext->CreateSolidColorBrush(pal.textSecondary, &secBr);
    m_d2dContext->CreateSolidColorBrush(pal.subPillFill, &pillBg);
    m_d2dContext->CreateSolidColorBrush(pal.subPillStroke, &pillStroke);
    m_d2dContext->CreateSolidColorBrush(pal.hoverFill, &hovBr);
    m_d2dContext->CreateSolidColorBrush(pal.accent, &accentBr);

    // 1. 内嵌 Search or open 搜索胶囊
    if (m_searchPillLocal.right > m_searchPillLocal.left + 20.0f) {
        const float r = (m_searchPillLocal.bottom - m_searchPillLocal.top) * 0.5f;
        const D2D1_ROUNDED_RECT sr = D2D1::RoundedRect(m_searchPillLocal, r, r);
        if (m_unifiedHoverZone == 1 && hovBr) {
            m_d2dContext->FillRoundedRectangle(sr, hovBr.Get());
        } else if (pillBg) {
            m_d2dContext->FillRoundedRectangle(sr, pillBg.Get());
        }
        if (pillStroke) {
            m_d2dContext->DrawRoundedRectangle(sr, pillStroke.Get(), 0.85f);
        }
        if (secBr) {
            const float gx = m_searchPillLocal.left + 15.0f;
            const float gy = (m_searchPillLocal.top + m_searchPillLocal.bottom) * 0.5f - 0.5f;
            m_d2dContext->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(gx, gy), 4.5f, 4.5f), secBr.Get(), 1.35f);
            m_d2dContext->DrawLine(D2D1::Point2F(gx + 3.2f, gy + 3.2f), D2D1::Point2F(gx + 6.2f, gy + 6.2f), secBr.Get(), 1.45f);
            if (m_unifiedSmallFmt) {
                const wchar_t* hint = L"Search or open";
                m_d2dContext->DrawTextW(
                    hint, static_cast<UINT32>(wcslen(hint)), m_unifiedSmallFmt.Get(),
                    D2D1::RectF(m_searchPillLocal.left + 28.0f, m_searchPillLocal.top, m_searchPillLocal.right - 10.0f, m_searchPillLocal.bottom),
                    secBr.Get());
            }
        }
    }

    // 2. 内嵌实时 SMTC 媒体胶囊
    if (m_mediaPillLocal.right > m_mediaPillLocal.left + 40.0f) {
        const MediaState& ms = m_ctx->Media().State();
        const float r = (m_mediaPillLocal.bottom - m_mediaPillLocal.top) * 0.5f;
        const D2D1_ROUNDED_RECT mr = D2D1::RoundedRect(m_mediaPillLocal, r, r);
        if (pillBg) {
            m_d2dContext->FillRoundedRectangle(mr, pillBg.Get());
        }
        if (pillStroke) {
            m_d2dContext->DrawRoundedRectangle(mr, pillStroke.Get(), 0.85f);
        }

        const float artSz = 24.0f;
        const float artX = m_mediaPillLocal.left + 7.0f;
        const float artY = (m_mediaPillLocal.top + m_mediaPillLocal.bottom - artSz) * 0.5f;
        const D2D1_RECT_F artR = D2D1::RectF(artX, artY, artX + artSz, artY + artSz);
        if (ms.hasSession && ms.coverBitmap) {
            ComPtr<ID2D1RoundedRectangleGeometry> cg;
            ComPtr<ID2D1Layer> cl;
            if (SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreateRoundedRectangleGeometry(D2D1::RoundedRect(artR, 6.0f, 6.0f), &cg)) &&
                SUCCEEDED(m_d2dContext->CreateLayer(&cl))) {
                m_d2dContext->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), cg.Get()), cl.Get());
                m_d2dContext->DrawBitmap(ms.coverBitmap, artR, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                m_d2dContext->PopLayer();
            }
        } else if (accentBr) {
            ComPtr<ID2D1SolidColorBrush> artBg;
            m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(pal.accent.r, pal.accent.g, pal.accent.b, 0.22f), &artBg);
            if (artBg) {
                m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(artR, 6.0f, 6.0f), artBg.Get());
            }
            if (m_unifiedSmallFmt) {
                m_unifiedSmallFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                m_d2dContext->DrawTextW(L"\x266B", 1, m_unifiedSmallFmt.Get(), artR, accentBr.Get());
                m_unifiedSmallFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            }
        }

        const float textL = artR.right + 7.0f;
        const float textR = m_mediaPrevLocal.left - 4.0f;
        if (textR > textL + 16.0f) {
            const float midY = (m_mediaPillLocal.top + m_mediaPillLocal.bottom) * 0.5f;
            const std::wstring title = ms.hasSession && !ms.title.empty() ? ms.title : L"媒体控制";
            const std::wstring artist = ms.hasSession && !ms.artist.empty() ? ms.artist : (ms.isPlaying ? L"正在播放" : L"待机");
            if (m_unifiedSmallFmt && priBr) {
                m_d2dContext->DrawTextW(title.c_str(), static_cast<UINT32>(title.size()), m_unifiedSmallFmt.Get(),
                                        D2D1::RectF(textL, midY - 13.0f, textR, midY + 1.0f), priBr.Get());
            }
            if (m_unifiedSubFmt && secBr) {
                m_d2dContext->DrawTextW(artist.c_str(), static_cast<UINT32>(artist.size()), m_unifiedSubFmt.Get(),
                                        D2D1::RectF(textL, midY, textR, midY + 13.0f), secBr.Get());
            }
        }

        auto drawMediaBtn = [&](const D2D1_RECT_F& rBtn, int zone, bool isPlayBtn) {
            const float cx = (rBtn.left + rBtn.right) * 0.5f;
            const float cy = (rBtn.top + rBtn.bottom) * 0.5f;
            if (isPlayBtn && accentBr) {
                const float rad = (m_unifiedHoverZone == zone) ? 11.5f : 10.5f;
                m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), accentBr.Get());
                ComPtr<ID2D1SolidColorBrush> onAcc;
                m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f), &onAcc);
                if (onAcc) {
                    if (ms.isPlaying) {
                        m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 3.6f, cy - 4.2f, cx - 1.2f, cy + 4.2f), 1.0f, 1.0f), onAcc.Get());
                        m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + 1.2f, cy - 4.2f, cx + 3.6f, cy + 4.2f), 1.0f, 1.0f), onAcc.Get());
                    } else {
                        ComPtr<ID2D1PathGeometry> tri;
                        ComPtr<ID2D1GeometrySink> sink;
                        if (SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreatePathGeometry(&tri)) && SUCCEEDED(tri->Open(&sink))) {
                            sink->BeginFigure(D2D1::Point2F(cx - 2.8f, cy - 4.5f), D2D1_FIGURE_BEGIN_FILLED);
                            sink->AddLine(D2D1::Point2F(cx + 4.5f, cy));
                            sink->AddLine(D2D1::Point2F(cx - 2.8f, cy + 4.5f));
                            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                            sink->Close();
                            m_d2dContext->FillGeometry(tri.Get(), onAcc.Get());
                        }
                    }
                }
            } else {
                if (m_unifiedHoverZone == zone && hovBr) {
                    m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 9.5f, 9.5f), hovBr.Get());
                }
                if (priBr) {
                    const bool isPrev = (zone == 2);
                    const float dir = isPrev ? -1.0f : 1.0f;
                    m_d2dContext->DrawLine(D2D1::Point2F(cx + dir * 3.2f, cy - 3.5f), D2D1::Point2F(cx + dir * 3.2f, cy + 3.5f), priBr.Get(), 1.3f);
                    m_d2dContext->DrawLine(D2D1::Point2F(cx - dir * 3.0f, cy - 3.2f), D2D1::Point2F(cx + dir * 1.8f, cy), priBr.Get(), 1.3f);
                    m_d2dContext->DrawLine(D2D1::Point2F(cx - dir * 3.0f, cy + 3.2f), D2D1::Point2F(cx + dir * 1.8f, cy), priBr.Get(), 1.3f);
                }
            }
        };
        drawMediaBtn(m_mediaPrevLocal, 2, false);
        drawMediaBtn(m_mediaPlayLocal, 3, true);
        drawMediaBtn(m_mediaNextLocal, 4, false);
    }
    // 2.5 可选实时系统性能迷你胶囊（CPU / RAM）
    if (m_metricsPillLocal.right > m_metricsPillLocal.left + 40.0f) {
        const float r = (m_metricsPillLocal.bottom - m_metricsPillLocal.top) * 0.5f;
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(m_metricsPillLocal, r, r);
        if (pillBg) m_d2dContext->FillRoundedRectangle(rr, pillBg.Get());
        if (pillStroke) m_d2dContext->DrawRoundedRectangle(rr, pillStroke.Get(), 0.85f);
        if (m_unifiedSubFmt && priBr) {
            wchar_t mbuf[48]{};
            swprintf_s(mbuf, L"CPU %d%% · RAM %d%%", m_cpuPercent, m_ramPercent);
            m_unifiedSubFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_d2dContext->DrawTextW(mbuf, static_cast<UINT32>(wcslen(mbuf)), m_unifiedSubFmt.Get(), m_metricsPillLocal, priBr.Get());
            m_unifiedSubFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
    }
}

// 左岛宽度：唯一尺寸源，与 DrawBarItems 的排布完全同源（加入窄屏/多应用安全上限防压盖 Duo）
float StatusBarModule::LeftIslandWidthDip() const {
    size_t n = 0;
    for (const auto& it : m_barItems) {
        if (!it.onRightSide) {
            ++n;
        }
    }
    if (n == 0) {
        return 28.0f;
    }
    const float block = static_cast<float>(n) * m_barItemSizeDip
                      + static_cast<float>(n - 1) * 8.0f;
    float desired = 14.0f + block + 14.0f;
    const float screenWDip = (m_monitorRect.right > m_monitorRect.left && m_dpiScale > 0.1f)
        ? (static_cast<float>(m_monitorRect.right - m_monitorRect.left) / m_dpiScale)
        : 1600.0f;
    const float maxAllowed = std::max(260.0f, screenWDip - m_duoW - 140.0f);
    return std::min(desired, maxAllowed);
}

void StatusBarModule::StartDuoAnimation(bool expand) {
    // 只要托盘或快捷浮窗处于打开状态，强制锁定中岛为展开态，严禁收起
    if (!expand && m_duoPopupHwnd != nullptr) {
        return;
    }
    if (!expand) {
        HideDuoQuickPopup();
    }
    const float targetP = expand ? 0.0f : 1.0f;
    const float dist = std::fabs(targetP - m_duoMorphP);
    if (dist < 0.001f && !m_duoAnimating) {
        m_duoTargetExpanded = expand;
        return;
    }
    m_duoAnimSettled = false;
    m_duoAnimating = true;
    m_duoTargetExpanded = expand;
    m_duoLeaveAt = 0;
    m_duoMorphFrom = m_duoMorphP;
    m_animFromT = m_rightExpandT;
    // 完整收起 1400ms / 完整反向展开 550ms；中途打断按剩余进度等比缩放时长，丝滑衔接零跳变
    const float baseDur = expand ? 0.55f : 1.40f;
    m_duoAnimDurSec = std::max(0.08f, baseDur * std::max(0.15f, dist));
    QueryPerformanceFrequency(&m_qpcFreq);
    QueryPerformanceCounter(&m_animStartQpc);
    if (m_glassBgHwnd) {
        KillTimer(m_glassBgHwnd, kTimerDuoAutoCollapse);
        if (expand) {
            SetTimer(m_glassBgHwnd, kTimerDuoHoverGuard, 50, nullptr);
        } else {
            KillTimer(m_glassBgHwnd, kTimerDuoHoverGuard);
        }
        SetTimer(m_glassBgHwnd, kTimerDuoAnim, 8, nullptr);
    }
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

bool StatusBarModule::OnRenderFrame(float dt) {
    if (!m_enabled || !m_barMode || m_fullscreenHidden || !m_d2dContext || !m_swapChain) {
        return false;
    }

    bool hoverAnimating = false;
    const float step = std::clamp(dt * 14.0f, 0.02f, 0.45f);
    if (m_itemHoverT.size() == m_barItems.size()) {
        for (size_t i = 0; i < m_itemHoverT.size(); ++i) {
            const float target = (!m_isDraggingBarItem && static_cast<int>(i) == m_hoverItem) ? 1.0f : 0.0f;
            const float diff = target - m_itemHoverT[i];
            if (std::fabs(diff) > 0.005f) {
                m_itemHoverT[i] += diff * step;
                hoverAnimating = true;
            } else {
                m_itemHoverT[i] = target;
            }
        }
    }
    // 拖拽换位时其余图标 ~150ms 平滑让位插值
    if (m_itemOffsetX.size() == m_barItems.size()) {
        const float offStep = std::clamp(dt * 18.0f, 0.04f, 0.55f);
        for (size_t i = 0; i < m_itemOffsetX.size(); ++i) {
            if (std::fabs(m_itemOffsetX[i]) > 0.15f) {
                m_itemOffsetX[i] *= (1.0f - offStep);
                hoverAnimating = true;
            } else {
                m_itemOffsetX[i] = 0.0f;
            }
        }
    }
    // 中岛 6 槽位悬停玻璃高亮插值
    for (int s = 0; s < 6; ++s) {
        const float target = (m_duoTargetExpanded && m_duoHoverSlot == s) ? 1.0f : 0.0f;
        const float diff = target - m_duoSlotHoverT[s];
        if (std::fabs(diff) > 0.005f) {
            m_duoSlotHoverT[s] += diff * step;
            hoverAnimating = true;
        } else {
            m_duoSlotHoverT[s] = target;
        }
    }

    const bool wasDuoAnimating = m_duoAnimating;
    if (m_duoAnimating) {
        StepDuoAnimation();
    }

    // 240Hz 级固定微步长弹簧物理驱动液态玻璃悬浮横向胶囊透镜（受 bulgeEffect 开关控制）
    std::optional<LensTarget> lensTarget;
    const bool bulgeOn = !m_ctx || m_ctx->ConfigMgr().Config().bulgeEffect;
    if (bulgeOn && !m_isDraggingBarItem && m_hoverItem >= 0 && m_hoverItem < static_cast<int>(m_barItems.size())) {
        const auto& it = m_barItems[static_cast<size_t>(m_hoverItem)];
        if (!it.onRightSide && it.rect.right > it.rect.left) {
            LensTarget lt{};
            lt.centerX = ((it.rect.left + it.rect.right) * 0.5f) * m_dpiScale;
            lt.centerY = ((m_leftPillLocal.top + m_leftPillLocal.bottom) * 0.5f) * m_dpiScale;
            const float pillH = (m_leftPillLocal.bottom - m_leftPillLocal.top);
            const float hDip = std::min(44.0f, pillH - 4.0f);
            const float wDip = std::max(64.0f, hDip * 1.42f);
            lt.width = wDip * m_dpiScale;
            lt.height = hDip * m_dpiScale;
            lt.cornerRadius = (hDip * 0.5f) * m_dpiScale;
            lensTarget = lt;
        }
    } else if (bulgeOn &&
               m_duoTargetExpanded && m_duoHoverSlot >= 0 && m_duoHoverSlot < 6 &&
               m_duoPillLocal.right > m_duoPillLocal.left + 40.0f) {
        const float duoW = m_duoPillLocal.right - m_duoPillLocal.left;
        const float slotW = (duoW - 36.0f) / 6.0f;
        const float pillH = (m_duoPillLocal.bottom - m_duoPillLocal.top);
        const float hDip = std::min(42.0f, pillH - 6.0f);
        const float wDip = std::max(58.0f, std::max(slotW + 10.0f, hDip * 1.35f));
        LensTarget lt{};
        lt.centerX = (m_duoPillLocal.left + 18.0f + (static_cast<float>(m_duoHoverSlot) + 0.5f) * slotW) * m_dpiScale;
        lt.centerY = ((m_duoPillLocal.top + m_duoPillLocal.bottom) * 0.5f) * m_dpiScale;
        lt.width = wDip * m_dpiScale;
        lt.height = hDip * m_dpiScale;
        lt.cornerRadius = (hDip * 0.5f) * m_dpiScale;
        lensTarget = lt;
    }
    const bool lensAnimating = m_lensEffect.UpdatePhysics(dt, lensTarget);
    const bool hotReloaded = m_lensEffect.TryHotReload();

    const bool hasFlashing = (m_ctx && m_ctx->HasAnyFlashingApp());
    if (wasDuoAnimating || m_duoAnimating || hoverAnimating || lensAnimating || hotReloaded || m_barDirty) {
        m_barDirty = false;
        RenderBarFrame();
        if (m_hitRgnPendingSync) {
            m_hitRgnPendingSync = false;
            SyncBarHitWindow(true);
        }
    }
    // 禁止用 hasFlashing 驱动 240Hz VSync 空转！有闪烁提醒时交由 kTimerBarTick 轻呼吸，彻底恢复真空闲 0% CPU
    (void)hasFlashing;
    return m_duoAnimating || hoverAnimating || lensAnimating;
}

void StatusBarModule::StepDuoAnimation() {
    if (!m_duoAnimating) {
        if (m_glassBgHwnd) {
            KillTimer(m_glassBgHwnd, kTimerDuoAnim);
        }
        return;
    }
    if (!m_qpcFreq.QuadPart) {
        QueryPerformanceFrequency(&m_qpcFreq);
    }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const double elapsed = static_cast<double>(now.QuadPart - m_animStartQpc.QuadPart)
                         / static_cast<double>(m_qpcFreq.QuadPart);

    // 统一双向可打断时间轴：m_duoMorphP ∈ [0.0 展开, 1.0 收起]
    // 收起总长 1400ms / 反向展开 550ms，外框在阶段 3 (p ∈ [0.38, 1.00]) 按 cubic-bezier(0.22, 1.0, 0.36, 1.0) 无过冲缩放
    const float dur = std::max(0.05f, m_duoAnimDurSec);
    const float targetP = m_duoTargetExpanded ? 0.0f : 1.0f;
    const float k = std::clamp(static_cast<float>(elapsed / dur), 0.0f, 1.0f);
    // 反向展开时对进度本身应用长尾减速曲线；正向收起时保持线性时间轴以便精确匹配 0.28/0.38/1.00 三阶段节点
    const float prog = m_duoTargetExpanded
        ? CubicBezierEase(k, 0.22f, 1.0f, 0.36f, 1.0f)
        : k;
    m_duoMorphP = std::clamp(m_duoMorphFrom + (targetP - m_duoMorphFrom) * prog, 0.0f, 1.0f);
    m_rightExpandT = 1.0f - m_duoMorphP;

    const float s3Raw = std::clamp((m_duoMorphP - 0.38f) / 0.62f, 0.0f, 1.0f);
    const float s3Ease = CubicBezierEase(s3Raw, 0.22f, 1.0f, 0.36f, 1.0f);
    m_duoW = std::clamp(256.0f + (52.0f - 256.0f) * s3Ease, 52.0f, 256.0f);

    if (k >= 1.0f) {
        m_duoMorphP = targetP;
        m_rightExpandT = 1.0f - targetP;
        m_duoW = m_duoTargetExpanded ? 256.0f : 52.0f;
        m_duoAnimating = false;
        if (m_glassBgHwnd) {
            KillTimer(m_glassBgHwnd, kTimerDuoAnim);
        }
        if (m_duoTargetExpanded) {
            m_duoAnimSettled = true;
            // 展开完成后挂 TME_LEAVE 并确保 50ms 联合热区守卫生效（收起时自动 KillTimer -> 0 空闲 CPU）
            if (m_duoHitHwnd) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = m_duoHitHwnd;
                TrackMouseEvent(&tme);
                m_trackingLeave = true;
            }
            if (m_glassBgHwnd) {
                SetTimer(m_glassBgHwnd, kTimerDuoHoverGuard, 50, nullptr);
            }
        } else {
            m_duoAnimSettled = false;
            m_trackingLeave = false;
            m_duoLeaveAt = 0;
            if (m_glassBgHwnd) {
                KillTimer(m_glassBgHwnd, kTimerDuoHoverGuard);
                KillTimer(m_glassBgHwnd, kTimerDuoAutoCollapse);
            }
        }
    }
}

float StatusBarModule::RightIslandWidthDip(bool expanded) const {
    // 收起态只有时间 + 日期 + 电池；展开态再塞入 中/Wi-Fi/音量
    int trayCount = 0;
    for (const auto& it : m_barItems) {
        if (it.onRightSide) {
            ++trayCount;
        }
    }
    const float alpha = expanded ? 1.0f : 0.0f;
    (void)alpha;

    const float leftPad = 14.0f;
    const float iconStep = 12.0f;       // 图标间距统一 12

    // 收起态固定留一个电池位；展开态按实际数量
        float iconsW = 0.0f;
    if (expanded) {
        iconsW = trayCount > 0
            ? trayCount * m_barItemSizeDip + (trayCount - 1) * iconStep
            : 0.0f;
    } else {
        // 收起态整块托盘收缩成一个 22x22 组合徽标
        iconsW = 22.0f;
    }

    return leftPad + 84.0f + (iconsW > 0.0f ? (10.0f + iconsW) : 0.0f) + 16.0f;
}

void StatusBarModule::DrawIslandGlass(const D2D1_RECT_F& rect, float radius, float alpha) {
    if (!m_d2dContext || !m_ctx || alpha <= 0.004f) {
        return;
    }
    using Microsoft::WRL::ComPtr;
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rect, radius, radius);

    // 1. 柔和悬浮阴影
    for (int i = 0; i < 4; ++i) {
        const float spread = 0.8f + static_cast<float>(i) * 1.25f;
        const float op = (0.11f - static_cast<float>(i) * 0.022f) * alpha;
        if (op <= 0.0f) continue;
        ComPtr<ID2D1SolidColorBrush> sh;
        if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, op), &sh))) {
            const D2D1_RECT_F sr = D2D1::RectF(rect.left - spread, rect.top - spread * 0.25f + 3.0f,
                                               rect.right + spread, rect.bottom + spread + 3.0f);
            m_d2dContext->DrawRoundedRectangle(D2D1::RoundedRect(sr, radius + spread, radius + spread), sh.Get(), 3.0f);
        }
    }

    // 2. 真圆角裁切：接入 3 级 GPU Dual-Kawase 实时模糊背景（壁纸 + WGC 重叠窗口），彻底告别廉价透明灰条
    ComPtr<ID2D1RoundedRectangleGeometry> clipGeo;
    ComPtr<ID2D1Layer> clipLayer;
    bool layerOn = false;
    if (SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreateRoundedRectangleGeometry(rr, &clipGeo)) &&
        SUCCEEDED(m_d2dContext->CreateLayer(&clipLayer))) {
        m_d2dContext->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), clipGeo.Get()), clipLayer.Get());
        layerOn = true;
    }

    if (m_blurredBackdropD2dBmp && m_lensTargetW == static_cast<UINT>(m_bgW) && m_lensTargetH == static_cast<UINT>(m_bgH)) {
        // 1:1 采样 Dual-Kawase 实时模糊底图（支持身后动态窗口实时模糊折射）
        m_d2dContext->DrawBitmap(m_blurredBackdropD2dBmp.Get(), rect, alpha * 0.96f,
                                 D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, rect);
    } else if (ID2D1Bitmap1* wp = m_ctx->Graphics().SharpWallpaper() ? m_ctx->Graphics().SharpWallpaper() : m_ctx->Graphics().BlurredWallpaper()) {
        const float monW = static_cast<float>(std::max(1L, m_monitorRect.right - m_monitorRect.left));
        const float monH = static_cast<float>(std::max(1L, m_monitorRect.bottom - m_monitorRect.top));
        const D2D1_SIZE_F bsz = wp->GetSize();
        const float u0 = std::clamp((static_cast<float>(m_bgWinX - m_monitorRect.left) + rect.left * m_dpiScale) / monW, 0.0f, 1.0f);
        const float v0 = std::clamp((static_cast<float>(m_bgWinY - m_monitorRect.top) + rect.top * m_dpiScale) / monH, 0.0f, 1.0f);
        const float u1 = std::clamp((static_cast<float>(m_bgWinX - m_monitorRect.left) + rect.right * m_dpiScale) / monW, 0.0f, 1.0f);
        const float v1 = std::clamp((static_cast<float>(m_bgWinY - m_monitorRect.top) + rect.bottom * m_dpiScale) / monH, 0.0f, 1.0f);
        if (u1 > u0 && v1 > v0) {
            m_d2dContext->DrawBitmap(wp, rect, alpha * 0.94f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
                                     D2D1::RectF(u0 * bsz.width, v0 * bsz.height, u1 * bsz.width, v1 * bsz.height));
        }
    }

    // 主题色板面纱 + 柔和顶部受光渐变（支持 Frost / Deep Teal / Obsidian / Sand / ClearGlass）
    const ThemePalette pal = m_ctx->CurrentThemePalette();
    ComPtr<ID2D1SolidColorBrush> veilBr;
    D2D1_COLOR_F surfCol = pal.surfaceFill;
    surfCol.a *= alpha;
    if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(surfCol, &veilBr))) {
        m_d2dContext->FillRoundedRectangle(rr, veilBr.Get());
    }
    {
        D2D1_COLOR_F sheenCol = pal.topSheen;
        sheenCol.a *= alpha;
        D2D1_GRADIENT_STOP sheenStops[2]{
            { 0.0f, sheenCol },
            { 1.0f, D2D1::ColorF(sheenCol.r, sheenCol.g, sheenCol.b, 0.0f) }
        };
        ComPtr<ID2D1GradientStopCollection> col;
        if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(sheenStops, 2, &col))) {
            const D2D1_RECT_F topBand = D2D1::RectF(rect.left, rect.top, rect.right, rect.top + 16.0f);
            ComPtr<ID2D1LinearGradientBrush> br;
            if (SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(topBand.left, topBand.top),
                                                        D2D1::Point2F(topBand.left, topBand.bottom)),
                    col.Get(), &br))) {
                m_d2dContext->FillRectangle(topBand, br.Get());
            }
        }
    }

    if (layerOn) {
        m_d2dContext->PopLayer();
    }

    // 3. 外圈压边 + 内圈顶部微光描边（跟随主题色板）
    ComPtr<ID2D1SolidColorBrush> darkRim;
    D2D1_COLOR_F outerCol = pal.outerStroke;
    outerCol.a *= alpha;
    if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(outerCol, &darkRim))) {
        m_d2dContext->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(rect.left + 0.45f, rect.top + 0.45f, rect.right - 0.45f, rect.bottom - 0.45f),
                              std::max(radius - 0.45f, 1.0f), std::max(radius - 0.45f, 1.0f)),
            darkRim.Get(), 0.85f);
    }
    D2D1_COLOR_F hiTop = pal.innerHighlightTop;
    hiTop.a *= alpha;
    D2D1_COLOR_F hiBot = pal.innerHighlightBot;
    hiBot.a *= alpha;
    D2D1_GRADIENT_STOP rimStops[3]{
        { 0.0f,  hiTop },
        { 0.35f, D2D1::ColorF(hiTop.r, hiTop.g, hiTop.b, hiTop.a * 0.25f) },
        { 1.0f,  hiBot }
    };
    ComPtr<ID2D1GradientStopCollection> rimCol;
    if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(rimStops, 3, &rimCol))) {
        ComPtr<ID2D1LinearGradientBrush> rimBr;
        if (SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(rect.left, rect.top), D2D1::Point2F(rect.left, rect.bottom)),
                rimCol.Get(), &rimBr))) {
            m_d2dContext->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(rect.left + 1.1f, rect.top + 1.1f, rect.right - 1.1f, rect.bottom - 1.1f),
                                  std::max(radius - 1.1f, 1.0f), std::max(radius - 1.1f, 1.0f)),
                rimBr.Get(), 0.75f);
        }
    }
}
void StatusBarModule::DrawBarStartGlyph(const D2D1_RECT_F& rect) {
    const D2D1_COLOR_F col = m_ctx ? m_ctx->CurrentThemePalette().textPrimary : D2D1::ColorF(0.97f, 0.98f, 1.0f, 0.95f);
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br;
    if (FAILED(m_d2dContext->CreateSolidColorBrush(col, &br))) {
        return;
    }
    // Windows 徽标：2x2 四个方块
    const float w = rect.right - rect.left;
    const float h = rect.bottom - rect.top;
    const float tile = w * 0.36f;
    const float gap = w * 0.08f;
    const float left = rect.left + (w - (tile * 2 + gap)) * 0.5f;
    const float top = rect.top + (h - (tile * 2 + gap)) * 0.5f;
    const float r = std::max(1.0f, tile * 0.14f);
    m_d2dContext->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(left, top, left + tile, top + tile), r, r), br.Get());
    m_d2dContext->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(left + tile + gap, top, left + tile * 2 + gap, top + tile), r, r), br.Get());
    m_d2dContext->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(left, top + tile + gap, left + tile, top + tile * 2 + gap), r, r), br.Get());
    m_d2dContext->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(left + tile + gap, top + tile + gap,
                                      left + tile * 2 + gap, top + tile * 2 + gap), r, r), br.Get());
}

void StatusBarModule::DrawBarTrayGlyph(const D2D1_RECT_F& rect, int glyph) {
    auto brush = [&](float a) -> Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> {
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br;
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.96f, 0.98f, 1.0f, a), &br);
        return br;
    };
    auto main = brush(0.92f);
    if (!main) {
        return;
    }

    const float w = rect.right - rect.left;
    const float h = rect.bottom - rect.top;
    const float cx = (rect.left + rect.right) * 0.5f;
    const float cy = (rect.top + rect.bottom) * 0.5f;
    // 托盘图标整体比应用图标小一号，才有"系统区域"的分量感
    const float s = std::min(w, h) * 0.62f;
    const float stroke = std::max(1.15f, s * 0.055f);
    auto line = [&](D2D1_POINT_2F a, D2D1_POINT_2F b, ID2D1Brush* b2) {
        m_d2dContext->DrawLine(a, b, b2, stroke);
    };

    if (glyph == 1) {
        // 音量：喇叭轮廓 + 两道右开圆弧（只开弧，不闭合）
        const float bodyW = s * 0.24f;
        const float bodyH = s * 0.34f;
        const float bx = cx - s * 0.46f;
        line(D2D1::Point2F(bx, cy - bodyH * 0.5f), D2D1::Point2F(bx + bodyW, cy - bodyH * 0.5f), main.Get());
        line(D2D1::Point2F(bx + bodyW, cy - bodyH * 0.5f), D2D1::Point2F(bx + bodyW, cy + bodyH * 0.5f), main.Get());
        line(D2D1::Point2F(bx + bodyW, cy + bodyH * 0.5f), D2D1::Point2F(bx, cy + bodyH * 0.5f), main.Get());
        line(D2D1::Point2F(bx, cy + bodyH * 0.5f), D2D1::Point2F(bx, cy - bodyH * 0.5f), main.Get());
        // 喇叭口
        line(D2D1::Point2F(bx + bodyW, cy - bodyH * 0.5f), D2D1::Point2F(cx - s * 0.16f, cy - s * 0.40f), main.Get());
        line(D2D1::Point2F(cx - s * 0.16f, cy - s * 0.40f), D2D1::Point2F(cx - s * 0.16f, cy + s * 0.40f), main.Get());
        line(D2D1::Point2F(cx - s * 0.16f, cy + s * 0.40f), D2D1::Point2F(bx + bodyW, cy + bodyH * 0.5f), main.Get());
        // 声波：两道同心短弧
        for (int k = 1; k <= 2; ++k) {
            const float r = s * (0.12f + 0.17f * k);
            const float ang = 0.62f;
            Microsoft::WRL::ComPtr<ID2D1PathGeometry> geo;
            if (FAILED(m_ctx->Graphics().D2DFactory()->CreatePathGeometry(&geo))) {
                continue;
            }
            Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(geo->Open(&sink))) {
                continue;
            }
            const D2D1_POINT_2F c = D2D1::Point2F(cx - s * 0.06f, cy);
            const D2D1_POINT_2F p0 = D2D1::Point2F(c.x + r * std::cos(-ang), c.y + r * std::sin(-ang));
            const D2D1_POINT_2F p1 = D2D1::Point2F(c.x + r * std::cos(ang), c.y + r * std::sin(ang));
            sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddArc(D2D1::ArcSegment(p1, D2D1::SizeF(r, r), 0.0f,
                                          D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->Close();
            m_d2dContext->DrawGeometry(geo.Get(), main.Get(), stroke);
        }
        return;
    }

    if (glyph == 2) {
        // Wi-Fi：三段同心上凸圆弧 + 底部一个小圆点。
        // 之前错在把圆心当起点再闭合，结果画成了实心楔形。
        const D2D1_POINT_2F c = D2D1::Point2F(cx, cy + s * 0.34f);
        for (int k = 0; k < 3; ++k) {
            const float r = s * (0.26f + 0.22f * k);
            const float half = 0.68f;   // 半角（弧度）
            const D2D1_POINT_2F p0 = D2D1::Point2F(c.x - r * std::sin(half), c.y - r * std::cos(half));
            const D2D1_POINT_2F p1 = D2D1::Point2F(c.x + r * std::sin(half), c.y - r * std::cos(half));
            Microsoft::WRL::ComPtr<ID2D1PathGeometry> geo;
            if (FAILED(m_ctx->Graphics().D2DFactory()->CreatePathGeometry(&geo))) {
                continue;
            }
            Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(geo->Open(&sink))) {
                continue;
            }
            sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddArc(D2D1::ArcSegment(p1, D2D1::SizeF(r, r), 0.0f,
                                          D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->Close();
            m_d2dContext->DrawGeometry(geo.Get(), main.Get(), stroke);
        }
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> dotBr = brush(0.92f);
        if (dotBr) {
            m_d2dContext->FillEllipse(
                D2D1::Ellipse(c, stroke * 1.15f, stroke * 1.15f), dotBr.Get());
        }
        return;
    }

    if (glyph == 3) {
        // 电池：横置外壳 + 右侧正极 + 内部电量条
        const float bw = s * 0.86f;
        const float bh = s * 0.44f;
        const D2D1_RECT_F shell = D2D1::RectF(cx - bw * 0.5f - s * 0.05f, cy - bh * 0.5f,
                                              cx + bw * 0.5f - s * 0.05f, cy + bh * 0.5f);
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(shell, bh * 0.22f, bh * 0.22f);
        m_d2dContext->DrawRoundedRectangle(rr, main.Get(), stroke);
        // 正极
        const float tipW = s * 0.06f;
        const float tipH = bh * 0.40f;
        m_d2dContext->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(shell.right + s * 0.015f, cy - tipH * 0.5f,
                                          shell.right + s * 0.015f + tipW, cy + tipH * 0.5f),
                              tipW * 0.4f, tipW * 0.4f),
            main.Get());
        // 内部电量条（约 70%）
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> fillBr = brush(0.88f);
        if (fillBr) {
            const float inset = stroke * 1.1f;
            const float fullW = (shell.right - shell.left) - inset * 2.0f;
            m_d2dContext->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(shell.left + inset, shell.top + inset,
                                shell.left + inset + fullW * 0.70f, shell.bottom - inset),
                    bh * 0.10f, bh * 0.10f),
                fillBr.Get());
        }
        return;
    }

    if (glyph == 4) {
        // 输入法状态：中文用"中"，英文用"英"
        if (!m_barTrayFormat) {
            HRESULT hr = m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
                L"Microsoft YaHei UI", nullptr,
                DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                12.0f, L"zh-CN", &m_barTrayFormat);
            if (FAILED(hr)) {
                m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
                    L"Segoe UI", nullptr,
                    DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                    12.0f, L"zh-CN", &m_barTrayFormat);
            }
            if (m_barTrayFormat) {
                m_barTrayFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                m_barTrayFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            }
        }
        if (m_barTrayFormat) {
            const wchar_t* txt = m_imeChinese ? L"中" : L"英";
            const D2D1_RECT_F box = D2D1::RectF(cx - s * 0.5f, cy - s * 0.5f,
                                                cx + s * 0.5f, cy + s * 0.5f);
            m_d2dContext->DrawTextW(txt, 1, m_barTrayFormat.Get(), box, main.Get());
        }
        return;
    }
}
void StatusBarModule::DrawTrayMorph(float /*t*/) {
    // Duo 同款三阶段几何形变动画（p = m_duoMorphP ∈ [0.0 展开态, 1.0 收起态]）：
    // 阶段 1 (p ∈ [0.00, 0.28])：左 4 图标右到左错峰 25ms 压缩淡变为 4 个半径 2.0px 实心圆点；电池淡出填充并水平缩成 2.4×13 圆头竖线
    // 阶段 2 (p ∈ [0.28, 0.38])：竖线向右下轻沉 2px 并弯曲成贴合半径 R=14.5px 的 22° 圆头短弧
    // 阶段 3 (p ∈ [0.38, 1.00])：短弧沿逆时针 CCW 绕实时 Wi-Fi 中心旋转（4点→12点→9点→6点→3点→12点→7:30），
    //                            过 8 点后拉伸至 255° 开环（底留 105° 缺口）；4 圆点沿二阶贝塞尔弧线错峰入轨（58°/79°/101°/122°）
    if (!m_d2dContext || !m_ctx) {
        return;
    }
    using Microsoft::WRL::ComPtr;
    const float p = std::clamp(m_duoMorphP, 0.0f, 1.0f);

    if (!m_roundStrokeStyle) {
        D2D1_STROKE_STYLE_PROPERTIES props{};
        props.startCap = D2D1_CAP_STYLE_ROUND;
        props.endCap = D2D1_CAP_STYLE_ROUND;
        props.dashCap = D2D1_CAP_STYLE_ROUND;
        props.lineJoin = D2D1_LINE_JOIN_ROUND;
        props.miterLimit = 2.0f;
        props.dashStyle = D2D1_DASH_STYLE_SOLID;
        m_ctx->Graphics().D2DFactory()->CreateStrokeStyle(props, nullptr, 0, &m_roundStrokeStyle);
    }

    const float cx = (m_duoPillLocal.left + m_duoPillLocal.right) * 0.5f;
    const float cy = (m_duoPillLocal.top + m_duoPillLocal.bottom) * 0.5f;
    const float duoL = m_duoPillLocal.left;
    const float duoR = m_duoPillLocal.right;
    const float slotW = (duoR - duoL - 36.0f) / 6.0f;
    auto slotCenter = [&](int i) {
        return duoL + 18.0f + (static_cast<float>(i) + 0.5f) * slotW;
    };
    const float exTray    = slotCenter(0);
    const float exIme     = slotCenter(1);
    const float exBright  = slotCenter(2);
    const float exVolume  = slotCenter(3);
    const float exWifi    = slotCenter(4);
    const float exBattery = slotCenter(5);

    const ThemePalette palMorph = m_ctx->CurrentThemePalette();
    auto lerp = [](float a, float b, float k) { return a + (b - a) * k; };
    auto strokeBrush = [&](float a) -> ComPtr<ID2D1SolidColorBrush> {
        ComPtr<ID2D1SolidColorBrush> b;
        D2D1_COLOR_F c = palMorph.textPrimary;
        c.a = std::clamp(c.a * a, 0.0f, 1.0f);
        m_d2dContext->CreateSolidColorBrush(c, &b);
        return b;
    };
    auto shadowBrush = [&](float a) -> ComPtr<ID2D1SolidColorBrush> {
        ComPtr<ID2D1SolidColorBrush> b;
        const float shA = palMorph.isLight ? (a * 0.14f) : a;
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, std::clamp(shA, 0.0f, 1.0f)), &b);
        return b;
    };
    // 逆时针（CCW）圆弧绘制：aStartDeg 逆时针扫向 aEndDeg（要求 aEndDeg <= aStartDeg）
    auto drawArcCcw = [&](float ccx, float ccy, float r, float aStartDeg, float aEndDeg,
                          ID2D1Brush* brush, float w) {
        constexpr float kDeg2Rad = 3.14159265f / 180.0f;
        const float span = std::fabs(aStartDeg - aEndDeg);
        if (span < 0.2f || r < 0.5f) return;
        const float a0 = aStartDeg * kDeg2Rad;
        const float a1 = aEndDeg * kDeg2Rad;
        ComPtr<ID2D1PathGeometry> geo;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(m_ctx->Graphics().D2DFactory()->CreatePathGeometry(&geo)) || FAILED(geo->Open(&sink))) {
            return;
        }
        sink->BeginFigure(D2D1::Point2F(ccx + r * std::cos(a0), ccy + r * std::sin(a0)),
                          D2D1_FIGURE_BEGIN_HOLLOW);
        D2D1_ARC_SEGMENT seg{};
        seg.point = D2D1::Point2F(ccx + r * std::cos(a1), ccy + r * std::sin(a1));
        seg.size = D2D1::SizeF(r, r);
        seg.rotationAngle = 0.0f;
        seg.sweepDirection = D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE;
        seg.arcSize = (span > 180.0f) ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL;
        sink->AddArc(&seg);
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        sink->Close();
        m_d2dContext->DrawGeometry(geo.Get(), brush, w, m_roundStrokeStyle.Get());
    };
    auto drawArcCw = [&](float ccx, float ccy, float r, float a0, float a1,
                         ID2D1Brush* brush, float w) {
        ComPtr<ID2D1PathGeometry> geo;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(m_ctx->Graphics().D2DFactory()->CreatePathGeometry(&geo)) || FAILED(geo->Open(&sink))) {
            return;
        }
        sink->BeginFigure(D2D1::Point2F(ccx + r * std::cos(a0), ccy + r * std::sin(a0)),
                          D2D1_FIGURE_BEGIN_HOLLOW);
        D2D1_ARC_SEGMENT seg{};
        seg.point = D2D1::Point2F(ccx + r * std::cos(a1), ccy + r * std::sin(a1));
        seg.size = D2D1::SizeF(r, r);
        seg.rotationAngle = 0.0f;
        seg.sweepDirection = D2D1_SWEEP_DIRECTION_CLOCKWISE;
        seg.arcSize = (std::fabs(a1 - a0) > 3.14159265f) ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL;
        sink->AddArc(&seg);
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        sink->Close();
        m_d2dContext->DrawGeometry(geo.Get(), brush, w, m_roundStrokeStyle.Get());
    };

    constexpr float PI = 3.14159265f;
    constexpr float kRingR = 14.5f;             // 外环轨道半径（14px~16px）
    constexpr float kArcStroke = 1.65f;
    constexpr float kWifiW = 1.35f;
    constexpr float kWifiBaseY = 4.6f;
    constexpr float kWifiDotR = 1.15f;
    constexpr float kWifiR[3] = { 3.6f, 6.2f, 8.8f };
    constexpr float kOrbitDotDeg[4] = { 58.0f, 79.0f, 101.0f, 122.0f }; // 底部 105° 缺口等角距落位
    constexpr float kShadowDy = 1.0f;

    auto drawWifiAt = [&](float wx, float wy, float alpha) {
        if (alpha <= 0.01f) return;
        const float halfA = 40.0f * PI / 180.0f;
        const float aS = -PI * 0.5f - halfA;
        const float aE = -PI * 0.5f + halfA;
        auto br = strokeBrush(alpha);
        auto sh = shadowBrush(0.45f * alpha);
        if (!br) return;
        if (sh) {
            for (int k = 0; k < 3; ++k) drawArcCw(wx, wy + kShadowDy, kWifiR[k], aS, aE, sh.Get(), kWifiW);
            m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(wx, wy + kShadowDy), kWifiDotR, kWifiDotR), sh.Get());
        }
        for (int k = 0; k < 3; ++k) drawArcCw(wx, wy, kWifiR[k], aS, aE, br.Get(), kWifiW);
        m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(wx, wy), kWifiDotR, kWifiDotR), br.Get());
    };

    // ===== 纯静态收起态（p >= 0.999）：255° 上方开环（4:30~7:30）+ 底部 4 点入轨（58°/79°/101°/122°）+ 居中 Wi-Fi =====
    if (p >= 0.999f) {
        auto sh = shadowBrush(0.55f);
        auto br = strokeBrush(0.98f);
        if (sh) drawArcCcw(cx, cy + 1.1f, kRingR, 37.5f, -217.5f, sh.Get(), kArcStroke);
        if (br) drawArcCcw(cx, cy, kRingR, 37.5f, -217.5f, br.Get(), kArcStroke);
        for (int k = 0; k < 4; ++k) {
            const float rad = kOrbitDotDeg[k] * PI / 180.0f;
            const float px = cx + kRingR * std::cos(rad);
            const float py = cy + kRingR * std::sin(rad);
            if (sh) m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px, py + 1.1f), 1.45f, 1.45f), sh.Get());
            if (br) m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px, py), 1.45f, 1.45f), br.Get());
        }
        drawWifiAt(cx, cy + kWifiBaseY, 1.0f);
        return;
    }

    // 延迟创建 Fluent / Lightning / IME 字体
    if (!m_duoFluentFormat && m_ctx && m_ctx->Graphics().DWriteFactory()) {
        auto* dw = m_ctx->Graphics().DWriteFactory();
        if (FAILED(dw->CreateTextFormat(L"Segoe Fluent Icons", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 15.0f, L"en-US", &m_duoFluentFormat)) || !m_duoFluentFormat) {
            dw->CreateTextFormat(L"Segoe MDL2 Assets", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 15.0f, L"en-US", &m_duoFluentFormat);
        }
        if (m_duoFluentFormat) {
            m_duoFluentFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_duoFluentFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    if (!m_duoLightningFormat && m_ctx && m_ctx->Graphics().DWriteFactory()) {
        auto* dw = m_ctx->Graphics().DWriteFactory();
        if (FAILED(dw->CreateTextFormat(L"Segoe Fluent Icons", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 8.5f, L"en-US", &m_duoLightningFormat)) || !m_duoLightningFormat) {
            dw->CreateTextFormat(L"Segoe MDL2 Assets", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 8.5f, L"en-US", &m_duoLightningFormat);
        }
        if (m_duoLightningFormat) {
            m_duoLightningFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_duoLightningFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    if (!m_duoImeFormat && m_ctx && m_ctx->Graphics().DWriteFactory()) {
        m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
            L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_MEDIUM,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13.5f, L"zh-CN", &m_duoImeFormat);
        if (m_duoImeFormat) {
            m_duoImeFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_duoImeFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }

    auto drawFluentGlyph = [&](wchar_t ch, float gx, float gy, float alpha) {
        if (!m_duoFluentFormat || alpha <= 0.01f) return;
        const D2D1_RECT_F box = D2D1::RectF(gx - 14.0f, gy - 14.0f, gx + 14.0f, gy + 14.0f);
        auto sh = shadowBrush(0.45f * alpha);
        if (sh) {
            m_d2dContext->DrawTextW(&ch, 1, m_duoFluentFormat.Get(),
                D2D1::RectF(box.left, box.top + kShadowDy, box.right, box.bottom + kShadowDy), sh.Get());
        }
        auto br = strokeBrush(0.94f * alpha);
        if (br) m_d2dContext->DrawTextW(&ch, 1, m_duoFluentFormat.Get(), box, br.Get());
    };

    // ---- 0. 展开态 6 槽位悬停玻璃高亮块（仅在展开态附近显示）----
    const float hoverFade = std::clamp(1.0f - p / 0.12f, 0.0f, 1.0f);
    if (hoverFade > 0.01f) {
        for (int s = 0; s < 6; ++s) {
            if (m_duoSlotHoverT[s] > 0.01f) {
                const float scx = slotCenter(s);
                ComPtr<ID2D1SolidColorBrush> hb;
                if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(
                        D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f * m_duoSlotHoverT[s] * hoverFade), &hb))) {
                    m_d2dContext->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(scx - 17.0f, cy - 17.0f, scx + 17.0f, cy + 17.0f), 10.0f, 10.0f),
                        hb.Get());
                }
            }
        }
    }

    // ---- 1. 实时 Wi-Fi 中心：阶段 1/2 保持在槽位 4，阶段 3 平滑平移至收起态圆心 cx ----
    const float s3Raw = std::clamp((p - 0.38f) / 0.62f, 0.0f, 1.0f);
    const float s3Ease = CubicBezierEase(s3Raw, 0.22f, 1.0f, 0.36f, 1.0f);
    const float wifiX = lerp(exWifi, cx, s3Ease);
    {
        const float fluentA = std::clamp(1.0f - s3Raw * 2.6f, 0.0f, 1.0f);
        const float arcA = std::clamp(s3Raw * 2.2f, 0.0f, 1.0f);
        if (fluentA > 0.01f) drawFluentGlyph(L'\uE701', wifiX, cy, fluentA);
        if (arcA > 0.01f) drawWifiAt(wifiX, cy + kWifiBaseY, arcA);
    }

    // ---- 2. 左侧 4 图标（^ / 中 / ☀ / 🔊）→ 阶段 1 右到左错峰 25ms 压点 → 阶段 3 沿二阶贝塞尔入轨 ----
    {
        const float baseY = cy + 5.0f;
        const float slotXs[4] = { exTray, exIme, exBright, exVolume };
        auto& audio = m_ctx->Audio();
        const wchar_t volGlyph = audio.IsMuted() ? L'\uE74F'
            : (audio.Volume() <= 0.01f ? L'\uE992' : (audio.Volume() <= 0.33f ? L'\uE993' : (audio.Volume() <= 0.66f ? L'\uE994' : L'\uE995')));

        for (int i = 0; i < 4; ++i) {
            // 从右到左错峰 25ms（25 / 1400 ≈ 0.01786）：i=3 先动，i=0 最后
            const float delayP = static_cast<float>(3 - i) * 0.01786f;
            const float localP1 = std::clamp((p - delayP) / (0.28f - 0.054f), 0.0f, 1.0f);
            const float e1 = CubicBezierEase(localP1, 0.22f, 1.0f, 0.36f, 1.0f);

            // 图标压缩淡出（scaleY 1.0 -> 0.22, alpha 1.0 -> 0.0）
            const float iconA = std::clamp(1.0f - e1 * 1.25f, 0.0f, 1.0f);
            if (iconA > 0.01f) {
                const float sy = lerp(1.0f, 0.22f, e1);
                const float ix = slotXs[i];
                const float iy = lerp(cy, baseY, e1);
                D2D1_MATRIX_3X2_F prevXf{};
                m_d2dContext->GetTransform(&prevXf);
                m_d2dContext->SetTransform(D2D1::Matrix3x2F::Scale(1.0f, sy, D2D1::Point2F(ix, iy)) * prevXf);
                if (i == 0) drawFluentGlyph(L'\uE70E', ix, iy, iconA);
                else if (i == 1 && m_duoImeFormat) {
                    const wchar_t* label = m_imeChinese ? L"中" : L"EN";
                    const D2D1_RECT_F box = D2D1::RectF(ix - 16.0f, iy - 12.0f, ix + 16.0f, iy + 12.0f);
                    auto tb = strokeBrush(0.92f * iconA);
                    if (tb) m_d2dContext->DrawTextW(label, static_cast<UINT32>(wcslen(label)), m_duoImeFormat.Get(), box, tb.Get());
                } else if (i == 2) drawFluentGlyph(L'\uE706', ix, iy, iconA);
                else if (i == 3) drawFluentGlyph(volGlyph, ix, iy, iconA);
                m_d2dContext->SetTransform(prevXf);
            }

            // 交叉淡变为半径 2.0px 实心圆点，并在阶段 3 短弧扫过左下方后从右到左错峰沿二阶贝塞尔入轨
            const float dotA = std::clamp((e1 - 0.35f) / 0.55f, 0.0f, 1.0f);
            if (dotA > 0.01f) {
                // 阶段 1/2 等距排在底线 [exTray..exVolume]
                const float p0x = slotXs[i];
                const float p0y = baseY;
                // 最终落位在半径 kRingR 的圆周底部 105° 缺口（i=3 -> 58°, i=2 -> 79°, i=1 -> 101°, i=0 -> 122°）
                const float targetDeg = kOrbitDotDeg[3 - i];
                const float targetRad = targetDeg * PI / 180.0f;
                const float p2x = wifiX + kRingR * std::cos(targetRad);
                const float p2y = cy + kRingR * std::sin(targetRad);

                // 短弧扫过左下方（s3Raw ≈ 0.30）后右到左错峰启动
                const float orbStart = 0.30f + static_cast<float>(3 - i) * 0.055f;
                const float orbU = CubicBezierEase(std::clamp((s3Raw - orbStart) / (1.0f - orbStart), 0.0f, 1.0f),
                                                   0.22f, 1.0f, 0.36f, 1.0f);
                // 二阶贝塞尔弧线控制点（向下微弯，顺着左下方圆弧滑入轨道）
                const float p1x = (p0x + p2x) * 0.5f - 4.0f;
                const float p1y = std::max(p0y, p2y) + 9.0f;
                const float omt = 1.0f - orbU;
                const float dx = omt * omt * p0x + 2.0f * omt * orbU * p1x + orbU * orbU * p2x;
                const float dy = omt * omt * p0y + 2.0f * omt * orbU * p1y + orbU * orbU * p2y;
                const float dotR = lerp(2.0f, 1.45f, orbU);

                auto sh = shadowBrush(0.48f * dotA);
                auto br = strokeBrush(0.96f * dotA);
                if (sh) m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dx, dy + kShadowDy), dotR, dotR), sh.Get());
                if (br) m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dx, dy), dotR, dotR), br.Get());
            }
        }
    }

    // ---- 3. 右侧电池（🔋）三阶段形变：水平缩成 2.4×13 竖线 → 起势弯成 22° 短弧 → 逆时针绕行 615° 拉伸成 255° 开环 ----
    if (p < 0.28f) {
        // 阶段 1 (p ∈ [0.00, 0.28])：淡出填充/闪电/电极，外框水平平滑收缩为 2.4×13 圆头竖线
        const float fillFade = std::clamp(1.0f - p / 0.10f, 0.0f, 1.0f);
        const float e1 = CubicBezierEase(std::clamp((p - 0.03f) / 0.25f, 0.0f, 1.0f), 0.22f, 1.0f, 0.36f, 1.0f);
        const float bw = lerp(20.0f, 2.4f, e1);
        const float bh = lerp(10.0f, 13.0f, e1);
        const float brRad = lerp(2.8f, 1.2f, e1);
        const float batCx = exBattery - 1.0f * (1.0f - e1);
        const D2D1_RECT_F body = D2D1::RectF(batCx - bw * 0.5f, cy - bh * 0.5f,
                                             batCx + bw * 0.5f, cy + bh * 0.5f);
        auto sh = shadowBrush(0.45f);
        auto br = strokeBrush(lerp(0.84f, 0.96f, e1));
        if (bw <= 3.6f) {
            // 接近竖线时填充为实心圆头竖条（宽 2.4px、高 13px）
            if (sh) m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(body.left, body.top + kShadowDy, body.right, body.bottom + kShadowDy), brRad, brRad), sh.Get());
            if (br) m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(body, brRad, brRad), br.Get());
        } else {
            if (sh) m_d2dContext->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(body.left, body.top + kShadowDy, body.right, body.bottom + kShadowDy), brRad, brRad), sh.Get(), 1.15f);
            if (br) m_d2dContext->DrawRoundedRectangle(D2D1::RoundedRect(body, brRad, brRad), br.Get(), 1.15f);
        }

        // 右侧电极与内部真实电量条在 p ∈ [0.00, 0.10] 先柔和淡出
        if (fillFade > 0.01f) {
            const D2D1_RECT_F tip = D2D1::RectF(body.right + 1.0f, cy - 1.9f, body.right + 2.6f, cy + 1.9f);
            auto tb = strokeBrush(0.75f * fillFade);
            if (tb) m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(tip, 0.8f, 0.8f), tb.Get());

            SYSTEM_POWER_STATUS ps{};
            const bool hasBat = GetSystemPowerStatus(&ps) && (ps.BatteryFlag & 128) == 0 && ps.BatteryLifePercent != 255;
            int pct = hasBat ? std::clamp(static_cast<int>(ps.BatteryLifePercent), 0, 100) : 100;
            bool charging = !hasBat || (ps.ACLineStatus == 1) || ((ps.BatteryFlag & 8) != 0);
            if (pct > 0 && bw > 9.0f) {
                const float inset = 2.05f;
                const float innerMaxW = std::max(0.0f, (body.right - body.left) - inset * 2.0f);
                const float innerH = std::max(2.0f, bh - inset * 2.0f);
                const float fillW = std::max(2.0f, innerMaxW * (static_cast<float>(pct) / 100.0f));
                ComPtr<ID2D1SolidColorBrush> fb;
                const D2D1_COLOR_F fc = charging
                    ? D2D1::ColorF(0.188f, 0.820f, 0.345f, 0.96f * fillFade)
                    : (pct <= 20 ? D2D1::ColorF(1.0f, 0.271f, 0.227f, 0.96f * fillFade)
                                 : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f * fillFade));
                if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(fc, &fb))) {
                    m_d2dContext->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(body.left + inset, cy - innerH * 0.5f,
                                                      body.left + inset + std::min(fillW, innerMaxW), cy + innerH * 0.5f),
                                          1.4f, 1.4f),
                        fb.Get());
                }
            }
            if (charging && m_duoLightningFormat) {
                const wchar_t bolt = L'\uE945';
                auto boltBr = strokeBrush(0.98f * fillFade);
                if (boltBr) m_d2dContext->DrawTextW(&bolt, 1, m_duoLightningFormat.Get(),
                    D2D1::RectF(batCx - 6.0f, cy - 6.0f, batCx + 6.0f, cy + 6.0f), boltBr.Get());
            }
        }
    } else if (p < 0.38f) {
        // 阶段 2 (p ∈ [0.28, 0.38])：竖线向右下轻沉 2px，并弯曲为贴合外环半径 R 的 22° 圆头短弧
        const float e2 = CubicBezierEase((p - 0.28f) / 0.10f, 0.22f, 1.0f, 0.36f, 1.0f);
        // 目标起点：以 wifiX 为圆心、半径 kRingR 在 4 点钟 (+30°) 处的 22° 短弧（+41° CCW 到 +19°）
        const float startCx = exBattery - kRingR * std::cos(30.0f * PI / 180.0f);
        const float arcCx = lerp(startCx + 2.0f * e2, wifiX, e2);
        const float arcCy = cy + 2.0f * (1.0f - std::fabs(e2 * 2.0f - 1.0f));
        const float spanDeg = lerp(6.0f, 22.0f, e2);
        const float strokeW = lerp(2.2f, 1.85f, e2);
        auto sh = shadowBrush(0.50f);
        auto br = strokeBrush(0.97f);
        if (sh) drawArcCcw(arcCx, arcCy + kShadowDy, kRingR, 30.0f + spanDeg * 0.5f, 30.0f - spanDeg * 0.5f, sh.Get(), strokeW);
        if (br) drawArcCcw(arcCx, arcCy, kRingR, 30.0f + spanDeg * 0.5f, 30.0f - spanDeg * 0.5f, br.Get(), strokeW);
    } else {
        // 阶段 3 (p ∈ [0.38, 1.00])：短弧绕实时 Wi-Fi 中心逆时针 CCW 绕行（4点→12点→9点→6点→3点→12点→7:30）
        // 前半段保持 22°~35° 短弧，扫过 8 点钟后平滑拉伸至 255°，定格在 4:30 (+37.5°) ~ 7:30 (-217.5°)，底留 105° 缺口
        const float headEase = CubicBezierEase(s3Raw, 0.22f, 1.0f, 0.36f, 1.0f);
        // 前导端：+19° 逆时针扫 596.5° 至 -577.5°（≡ +142.5°，即 7:30 位置）
        const float headDeg = lerp(19.0f, -577.5f, headEase);
        // 弧长：前半段（s3Raw <= 0.52）保持 22°~34°；扫过 8 点钟后（s3Raw > 0.52）平滑拉伸至 255°
        float spanDeg = 22.0f;
        if (s3Raw <= 0.52f) {
            spanDeg = lerp(22.0f, 34.0f, s3Raw / 0.52f);
        } else {
            const float stretch = CubicBezierEase((s3Raw - 0.52f) / 0.48f, 0.22f, 1.0f, 0.36f, 1.0f);
            spanDeg = lerp(34.0f, 255.0f, stretch);
        }
        const float tailDeg = headDeg + spanDeg; // tailDeg > headDeg，从 tailDeg 逆时针扫向 headDeg
        const float strokeW = lerp(1.85f, kArcStroke, s3Ease);
        auto sh = shadowBrush(0.55f);
        auto br = strokeBrush(0.98f);
        if (sh) drawArcCcw(wifiX, cy + kShadowDy, kRingR, tailDeg, headDeg, sh.Get(), strokeW);
        if (br) drawArcCcw(wifiX, cy, kRingR, tailDeg, headDeg, br.Get(), strokeW);
    }
}

void StatusBarModule::DrawBarItems() {
    if (!m_barMode || !m_d2dContext || m_barItems.empty()) {
        return;
    }
    using Microsoft::WRL::ComPtr;
    const float pillH = m_leftPillLocal.bottom - m_leftPillLocal.top;
    const float iconSize = m_barItemSizeDip;   // 唯一尺寸源

    // ===== 左岛：按岛中心反推起点，左右留白恒等、间距完全均匀 =====
    std::vector<int> leftIdx;
    std::vector<int> rightIdx;
    for (int i = 0; i < static_cast<int>(m_barItems.size()); ++i) {
        (m_barItems[i].onRightSide ? rightIdx : leftIdx).push_back(i);
    }
    if (m_itemHoverT.size() != m_barItems.size()) {
        m_itemHoverT.assign(m_barItems.size(), 0.0f);
    }

    constexpr float kPadX = 14.0f;
    constexpr float kGap = 8.0f;
    const int nLeft = static_cast<int>(leftIdx.size());
    const float availW = std::max(40.0f, (m_leftPillLocal.right - m_leftPillLocal.left) - kPadX * 2.0f);
    const float rawContentW = static_cast<float>(nLeft) * iconSize
                            + static_cast<float>(std::max(0, nLeft - 1)) * kGap;
    float effSize = iconSize;
    float effGap = kGap;
    if (rawContentW > availW && nLeft > 0) {
        const float shrink = availW / rawContentW;
        effSize = std::max(24.0f, iconSize * shrink);
        effGap = std::max(2.0f, kGap * shrink);
    }
    const float effY = m_leftPillLocal.top + (pillH - effSize) * 0.5f;
    const float contentW = static_cast<float>(nLeft) * effSize
                         + static_cast<float>(std::max(0, nLeft - 1)) * effGap;
    float x = (m_leftPillLocal.left + m_leftPillLocal.right - contentW) * 0.5f;
    for (int i : leftIdx) {
        auto& item = m_barItems[i];
        item.rect = D2D1::RectF(x, effY, x + effSize, effY + effSize);
        x += effSize + effGap;
    }

    // ===== 右岛：右边缘锚定，时钟位置固定不动 =====
    (void)0;   // clockW 已并入 m_clockPillLocal 宽度
    const float iconStep = 12.0f;
    (void)0;   // clockRight 已改用整岛矩形
    const float iconRight = m_clockPillLocal.left - 10.0f;
    const float iconY = m_rightPillLocal.top + (pillH - iconSize) * 0.5f;

    // 收起态只留一个电池位（最右），展开态按 12px 间距向左铺开
    // t 未使用：右岛绘制已全部交给 DrawTrayMorph
    float ix = iconRight;
    if (true) {
        for (int k = static_cast<int>(rightIdx.size()) - 1; k >= 0; --k) {
            const int i = rightIdx[k];
            auto& item = m_barItems[i];
            ix -= iconSize;
            item.rect = D2D1::RectF(ix, iconY, ix + iconSize, iconY + iconSize);
            ix -= iconStep;
        }
    }

    // ===== 绘制（拖拽中的图标留到最后置顶绘制，并彻底移除底部小白点/白杠）=====
    if (m_itemOffsetX.size() != m_barItems.size()) {
        m_itemOffsetX.assign(m_barItems.size(), 0.0f);
    }
    if (!m_badgeFormat && m_ctx && m_ctx->Graphics().DWriteFactory()) {
        m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            9.5f, L"zh-CN", &m_badgeFormat);
        if (m_badgeFormat) {
            m_badgeFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_badgeFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }

    const HWND fgHwnd = GetForegroundWindow();
    auto drawSingleLeftItem = [&](int i, bool isDragged) {
        auto& item = m_barItems[i];
        const D2D1_RECT_F& r = item.rect;
        const float w = r.right - r.left;
        if (w <= 0.5f || item.onRightSide) {
            return;
        }
        (void)w;

        const float ht = (!m_isDraggingBarItem && i < static_cast<int>(m_itemHoverT.size())) ? m_itemHoverT[i] : 0.0f;
        const bool isFlashing = (!item.isStart && item.trayGlyph == 0 && m_ctx && m_ctx->IsExeFlashing(item.exe));
        float flashLift = 0.0f;
        if (isFlashing) {
            const ULONGLONG fStart = m_ctx->FlashStartMs(item.exe);
            const float fSec = static_cast<float>(GetTickCount64() - fStart) * 0.001f;
            if (fSec < 0.9f) {
                flashLift = -3.8f * std::exp(-fSec * 3.6f) * std::fabs(std::sin(fSec * 12.5f));
            }
        }
        const float scale = isDragged ? 1.08f : (1.0f + 0.08f * ht);
        const float offsetX = isDragged ? 0.0f : m_itemOffsetX[i];
        const float cx = isDragged ? m_dragCursorX : ((r.left + r.right) * 0.5f + offsetX);
        const float cy = (r.top + r.bottom) * 0.5f + flashLift;
        const float half = 15.0f * scale;   // 图标本体 30 DIP
        const D2D1_RECT_F dr = D2D1::RectF(cx - half, cy - half, cx + half, cy + half);

        // 悬停/前台激活底色：严格 38x38、圆角 10、垂直居中于 52 DIP 胶囊内（上下各留 7 DIP 呼吸空隙）
        bool isActiveFg = false;
        for (HWND h : item.windows) {
            if (h && h == fgHwnd) {
                isActiveFg = true;
                break;
            }
        }
        if (m_lensPassSkipHoverIcon && !m_isDraggingBarItem && i == m_hoverItem) {
            return;
        }
        if (isDragged || isActiveFg || (!m_lensEffect.IsActive() && (ht > 0.01f || (!m_isDraggingBarItem && i == m_hoverItem)))) {
            ComPtr<ID2D1SolidColorBrush> hl;
            const float activeA = (isDragged || isActiveFg) ? 0.15f : 0.0f;
            const float hoverA = 0.13f * std::max(ht, (!m_isDraggingBarItem && i == m_hoverItem) ? 1.0f : 0.0f);
            const float a = std::max(activeA, hoverA);
            const float hHalf = 19.0f;
            const float pillMidY = (m_leftPillLocal.top + m_leftPillLocal.bottom) * 0.5f;
            const D2D1_ROUNDED_RECT tileRR = D2D1::RoundedRect(
                D2D1::RectF(cx - hHalf, pillMidY - hHalf, cx + hHalf, pillMidY + hHalf),
                10.0f, 10.0f);
            if (a > 0.005f && SUCCEEDED(m_d2dContext->CreateSolidColorBrush(
                    D2D1::ColorF(1.0f, 1.0f, 1.0f, a), &hl))) {
                m_d2dContext->FillRoundedRectangle(tileRR, hl.Get());
            }
            if (isActiveFg) {
                ComPtr<ID2D1SolidColorBrush> tileRim;
                if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(
                        D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f), &tileRim))) {
                    m_d2dContext->DrawRoundedRectangle(tileRR, tileRim.Get(), 0.75f);
                }
                // 前台激活窗口底部精致微光指示条（14x2.4 DIP）
                ComPtr<ID2D1SolidColorBrush> pillBr;
                if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(
                        D2D1::ColorF(0.62f, 0.85f, 1.0f, 0.92f), &pillBr))) {
                    const float indY = m_leftPillLocal.bottom - 3.6f;
                    m_d2dContext->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(cx - 7.0f, indY - 1.2f, cx + 7.0f, indY + 1.2f), 1.2f, 1.2f),
                        pillBr.Get());
                }
            }
        }

        if (item.isStart) {
            DrawBarStartGlyph(dr);
            return;
        }
        if (item.trayGlyph != 0) {
            DrawBarTrayGlyph(dr, item.trayGlyph);
            return;
        }
        if (isFlashing) {
            // 新消息高级呼吸提醒底托（绘制在图标下方，不被遮盖）：暖琥珀/珊瑚红柔和发光胶囊 + 顶部 1px 亮边
            const float phase = static_cast<float>(GetTickCount64() % 1800) / 1800.0f * 6.2831853f;
            const float breath = 0.62f + 0.38f * (0.5f + 0.5f * std::sin(phase));
            const float hHalf = 19.0f;
            const float pillMidY = (m_leftPillLocal.top + m_leftPillLocal.bottom) * 0.5f;
            const D2D1_RECT_F alertR = D2D1::RectF(cx - hHalf, pillMidY - hHalf, cx + hHalf, pillMidY + hHalf);
            D2D1_GRADIENT_STOP aStops[2]{
                { 0.0f, D2D1::ColorF(1.0f, 0.451f, 0.216f, 0.38f * breath) },
                { 1.0f, D2D1::ColorF(1.0f, 0.28f, 0.22f, 0.24f * breath) }
            };
            ComPtr<ID2D1GradientStopCollection> aCol;
            ComPtr<ID2D1LinearGradientBrush> aBr;
            if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(aStops, 2, &aCol)) &&
                SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(alertR.left, alertR.top), D2D1::Point2F(alertR.left, alertR.bottom)),
                    aCol.Get(), &aBr))) {
                m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(alertR, 10.0f, 10.0f), aBr.Get());
            }
            ComPtr<ID2D1SolidColorBrush> aRim;
            if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.686f, 0.431f, 0.58f * breath), &aRim))) {
                m_d2dContext->DrawRoundedRectangle(D2D1::RoundedRect(alertR, 10.0f, 10.0f), aRim.Get(), 1.0f);
            }
        }
        if (item.icon) {
            m_d2dContext->DrawBitmap(item.icon.Get(), dr, 1.0f,
                                     D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, nullptr);
        }

        // 图标下方醒目橙红发光指示条（切回该窗口立即清除）
        if (isFlashing) {
            const float phase = static_cast<float>(GetTickCount64() % 1800) / 1800.0f * 6.2831853f;
            const float breath = 0.62f + 0.38f * (0.5f + 0.5f * std::sin(phase));
            ComPtr<ID2D1SolidColorBrush> haloBr, coreBr;
            const float dotY = m_leftPillLocal.bottom - 5.0f;
            if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.52f, 0.22f, 0.50f * breath), &haloBr))) {
                m_d2dContext->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(cx - 9.5f, dotY - 2.6f, cx + 9.5f, dotY + 2.6f), 2.6f, 2.6f), haloBr.Get());
            }
            if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.42f, 0.26f, 1.0f), &coreBr))) {
                m_d2dContext->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(cx - 6.0f, dotY - 1.6f, cx + 6.0f, dotY + 1.6f), 1.6f, 1.6f), coreBr.Get());
            }
        }

        // 多窗口计数角标（仅 windowCount >= 2 时在右上角绘制直径 14 DIP 深色半透明微玻璃圆点 + 9.5 DIP 白字）
        const size_t winCount = item.windows.size();
        if (winCount >= 2 && m_badgeFormat) {
            const float bx = cx + 13.5f;
            const float by = cy - 12.5f;
            const float br = 7.0f;
            ComPtr<ID2D1SolidColorBrush> bgBr;
            if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(
                    D2D1::ColorF(0.07f, 0.09f, 0.13f, 0.82f), &bgBr))) {
                m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by), br, br), bgBr.Get());
            }
            ComPtr<ID2D1SolidColorBrush> rimBr;
            if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(
                    D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.34f), &rimBr))) {
                m_d2dContext->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by), br - 0.5f, br - 0.5f), rimBr.Get(), 1.0f);
            }
            ComPtr<ID2D1SolidColorBrush> txtBr;
            if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(
                    D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f), &txtBr))) {
                wchar_t numBuf[8]{};
                if (winCount > 9) {
                    wcscpy_s(numBuf, L"9+");
                } else {
                    swprintf_s(numBuf, L"%zu", winCount);
                }
                const D2D1_RECT_F tr = D2D1::RectF(bx - br, by - br, bx + br, by + br);
                m_d2dContext->DrawTextW(numBuf, static_cast<UINT32>(wcslen(numBuf)),
                                        m_badgeFormat.Get(), tr, txtBr.Get());
            }
        }
    };

    // 左岛内按钮与悬停底色严格裁切在外层胶囊几何内（保留 3.5 DIP 内边距），杜绝直角溢出
    ComPtr<ID2D1RoundedRectangleGeometry> leftClipGeo;
    ComPtr<ID2D1Layer> leftClipLayer;
    bool leftClipOn = false;
    {
        const float leftRad = std::min((m_leftPillLocal.bottom - m_leftPillLocal.top) * 0.5f, 26.0f);
        const D2D1_ROUNDED_RECT clipRR = D2D1::RoundedRect(
            D2D1::RectF(m_leftPillLocal.left + 3.5f, m_leftPillLocal.top + 3.5f,
                        m_leftPillLocal.right - 3.5f, m_leftPillLocal.bottom - 3.5f),
            std::max(leftRad - 3.5f, 6.0f), std::max(leftRad - 3.5f, 6.0f));
        if (SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreateRoundedRectangleGeometry(clipRR, &leftClipGeo)) &&
            SUCCEEDED(m_d2dContext->CreateLayer(&leftClipLayer))) {
            m_d2dContext->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), leftClipGeo.Get()), leftClipLayer.Get());
            leftClipOn = true;
        }
    }

    for (int i = 0; i < static_cast<int>(m_barItems.size()); ++i) {
        if (m_isDraggingBarItem && i == m_dragItemIdx) {
            continue;
        }
        drawSingleLeftItem(i, false);
    }
    if (m_isDraggingBarItem && m_dragItemIdx >= 0 && m_dragItemIdx < static_cast<int>(m_barItems.size())) {
        drawSingleLeftItem(m_dragItemIdx, true);
    }

    if (leftClipOn) {
        m_d2dContext->PopLayer();
    }

    if (m_ctx && m_ctx->ConfigMgr().Config().unifiedBarMode) {
        DrawUnifiedSegments();
        // 融合底栏内原汁原味保留 Duo 三阶段展开/收起几何形变动画
        m_d2dContext->PushAxisAlignedClip(m_duoPillLocal, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        DrawTrayMorph(m_rightExpandT);
        m_d2dContext->PopAxisAlignedClip();
        m_d2dContext->PushAxisAlignedClip(m_clockPillLocal, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        DrawBarClock(pillH, pillH, 0.0f);
        m_d2dContext->PopAxisAlignedClip();
    } else {
        // 组合徽标 <-> 托盘列队的形变层，画在图标之上、时钟之下
        m_d2dContext->PushAxisAlignedClip(m_duoPillLocal, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        DrawTrayMorph(m_rightExpandT);
        m_d2dContext->PopAxisAlignedClip();
        m_d2dContext->PushAxisAlignedClip(m_clockPillLocal, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        DrawBarClock(pillH, pillH, 0.0f);
        m_d2dContext->PopAxisAlignedClip();
    }
}
void StatusBarModule::SyncAndRenderGlass(HWND trayHwnd) {
    if (!m_glassBgHwnd || !m_ctx || m_fullscreenHidden || (!trayHwnd && !m_barMode)) {
        return;
    }

    RECT trayRect{};
    const bool hasTrayRect = trayHwnd && GetWindowRect(trayHwnd, &trayRect) &&
                             (trayRect.left > -10000 && trayRect.top > -10000);
    if (!hasTrayRect || m_barMode) {
        // 原生任务栏已移出屏幕外（-32000）防闪现时，直接锚定主显示器底边
        HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hMon, &mi)) {
            m_monitorRect = mi.rcMonitor;
        }
        const int desiredH = static_cast<int>(std::lround(52.0f * m_dpiScale));
        const bool isUnified = m_ctx->ConfigMgr().Config().unifiedBarMode;
        const int bottomMargin = static_cast<int>(std::lround((isUnified ? 10.0f : 6.0f) * m_dpiScale));
        m_glassScreenRect = m_monitorRect;
        m_glassScreenRect.bottom = m_monitorRect.bottom - bottomMargin;
        m_glassScreenRect.top = m_glassScreenRect.bottom - desiredH;
    } else {
        ClearTaskbarBackdrop(trayHwnd);
        SetTaskbarAccentState(trayHwnd, 2 /*TRANSPARENTGRADIENT*/, 0x00000000);
        const int trayH = trayRect.bottom - trayRect.top;
        const int desiredH = static_cast<int>(std::lround(52.0f * m_dpiScale));   // 胶囊 52 DIP
        const int pillTopPx = trayRect.top + (trayH - desiredH) / 2;
        m_glassScreenRect = trayRect;
        m_glassScreenRect.top = pillTopPx;
        m_glassScreenRect.bottom = pillTopPx + desiredH;
    }

    const int pillW = m_glassScreenRect.right - m_glassScreenRect.left;
    const int pillH = m_glassScreenRect.bottom - m_glassScreenRect.top;
    if (pillW <= 20 || pillH <= 10) {
        return;
    }

    m_shadowPadPx = static_cast<int>(std::lround(13.0f * m_dpiScale));   // 52 + 13*2 = 78 DIP 窗口
    const int winX = m_glassScreenRect.left - m_shadowPadPx;
    const int winY = m_glassScreenRect.top - m_shadowPadPx;
    const int w = pillW + m_shadowPadPx * 2;
    const int h = pillH + m_shadowPadPx * 2;

    const bool boundsChanged = (w != m_bgW || h != m_bgH || winX != m_bgWinX || winY != m_bgWinY);
    bool needRecreate = (!m_swapChain || !m_d2dContext);
    bool sizeChanged = (w != m_bgW || h != m_bgH);
    m_bgW = w;
    m_bgH = h;
    m_bgWinX = winX;
    m_bgWinY = winY;

    // 仅在首次创建或几何变化时调整窗口位置与 Z 序，严禁 1 秒定时器无脑强刷 HWND_TOPMOST 抢占截图浮层
    if (needRecreate || boundsChanged || !m_firstFrameReady) {
        SetWindowPos(
            m_glassBgHwnd,
            m_barMode ? HWND_TOPMOST : trayHwnd,
            winX,
            winY,
            m_bgW,
            m_bgH,
            SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        if (m_duoHitHwnd && m_barMode && !m_fullscreenHidden) {
            SetWindowPos(m_duoHitHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
    }

    if (needRecreate) {
        if (!CreateRenderResources()) {
            return;
        }
    } else if (sizeChanged) {
        ReleaseLensTargets();
        m_d2dContext->SetTarget(nullptr);
        m_swapChainRTV.Reset();
        m_targetBitmap.Reset();
        m_swapChain->ResizeBuffers(2, static_cast<UINT>(m_bgW), static_cast<UINT>(m_bgH),
                                   DXGI_FORMAT_B8G8R8A8_UNORM, 0);
        BindBackBuffer();
    }

    RenderBarFrame();
    // 首帧数据真正提交呈现后再显示窗口，杜绝启动阶段出现空白胶囊卡在屏幕底部
    if (!m_firstFrameReady && !m_fullscreenHidden) {
        m_firstFrameReady = true;
        ShowWindow(m_glassBgHwnd, SW_SHOWNOACTIVATE);
        if (m_duoHitHwnd && m_barMode) {
            ShowWindow(m_duoHitHwnd, SW_SHOWNOACTIVATE);
        }
    }
}

void StatusBarModule::DrawForegroundHoveredIcon() {
    if (m_isDraggingBarItem || m_hoverItem < 0 || m_hoverItem >= static_cast<int>(m_barItems.size())) {
        return;
    }
    const auto& item = m_barItems[static_cast<size_t>(m_hoverItem)];
    if (item.onRightSide || item.rect.right <= item.rect.left) {
        return;
    }
    const float cx = (item.rect.left + item.rect.right) * 0.5f;
    const float cy = (item.rect.top + item.rect.bottom) * 0.5f;
    // 清晰锐利 1.06x 前景图标叠绘在液态玻璃透镜最上层
    const float half = 15.0f * 1.06f;
    const D2D1_RECT_F dr = D2D1::RectF(cx - half, cy - half, cx + half, cy + half);
    if (item.isStart) {
        DrawBarStartGlyph(dr);
    } else if (item.trayGlyph != 0) {
        DrawBarTrayGlyph(dr, item.trayGlyph);
    } else if (item.icon) {
        m_d2dContext->DrawBitmap(item.icon.Get(), dr, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, nullptr);
    }
}

void StatusBarModule::RenderBarFrame() {
    if (!m_glassBgHwnd || !m_ctx || m_fullscreenHidden || !m_d2dContext || !m_swapChain || m_bgW <= 0 || m_bgH <= 0) {
        return;
    }

    const int pillW = m_glassScreenRect.right - m_glassScreenRect.left;
    const int pillH = m_glassScreenRect.bottom - m_glassScreenRect.top;
    if (pillW <= 20 || pillH <= 10) {
        return;
    }

    const float padDip = static_cast<float>(m_shadowPadPx) / m_dpiScale;
    const float pillWDip = static_cast<float>(pillW) / m_dpiScale;
    const float pillHDip = static_cast<float>(pillH) / m_dpiScale;

    const bool isUnified = m_ctx->ConfigMgr().Config().unifiedBarMode;
    const float pillTopD = padDip;
    const float pillBotD = padDip + pillHDip;
    const float leftW = LeftIslandWidthDip();

    if (isUnified) {
        // ===== Lucent 风格单条融合悬浮胶囊布局（内嵌动态展开/收起 Duo 引擎 + 窄屏/多应用自适应收缩）=====
        const float duoSlotsW = m_duoW;
        const float clockW = 78.0f;
        const float maxTotalW = std::max(320.0f, pillWDip - 24.0f);
        // 优先保障：应用区 + Duo 动态区 + 时钟永不被裁切；空间紧张时平滑收窄或隐藏搜索/媒体胶囊
        const float baseCoreW = leftW + duoSlotsW + clockW + 24.0f;
        const float extraAvail = std::max(0.0f, maxTotalW - baseCoreW);

        float searchW = 0.0f;
        float mediaW = 0.0f;
        float metricsW = 0.0f;
        const bool wantMetrics = m_ctx->ConfigMgr().Config().statusBarShowMetrics;
        float remainAvail = extraAvail;
        if (wantMetrics && remainAvail >= 118.0f + 8.0f) {
            metricsW = 118.0f;
            remainAvail -= (metricsW + 8.0f);
        }
        if (remainAvail >= 148.0f + 190.0f + 16.0f) {
            searchW = 148.0f;
            mediaW = 190.0f;
        } else if (remainAvail >= 92.0f + 128.0f + 16.0f) {
            const float usable = remainAvail - 16.0f;
            searchW = std::clamp(usable * 0.42f, 92.0f, 148.0f);
            mediaW = std::clamp(usable - searchW, 128.0f, 190.0f);
        } else if (remainAvail >= 120.0f + 8.0f) {
            mediaW = std::min(190.0f, remainAvail - 8.0f);
        } else if (remainAvail >= 84.0f + 8.0f) {
            searchW = std::min(148.0f, remainAvail - 8.0f);
        }

        const float extrasW = (searchW > 0.0f ? (8.0f + searchW) : 0.0f)
                            + (mediaW > 0.0f ? (8.0f + mediaW) : 0.0f)
                            + (metricsW > 0.0f ? (8.0f + metricsW) : 0.0f);
        const float totalW = std::min(maxTotalW, leftW + extrasW + 8.0f + duoSlotsW + 6.0f + clockW + 10.0f);
        const float startX = padDip + (pillWDip - totalW) * 0.5f;

        m_unifiedPillLocal = D2D1::RectF(startX, pillTopD, startX + totalW, pillBotD);
        m_leftPillLocal    = D2D1::RectF(startX, pillTopD, startX + leftW, pillBotD);

        float curX = m_leftPillLocal.right;
        const float midY = (pillTopD + pillBotD) * 0.5f;
        if (searchW > 0.0f) {
            curX += 8.0f;
            m_searchPillLocal = D2D1::RectF(curX, midY - 17.0f, curX + searchW, midY + 17.0f);
            curX = m_searchPillLocal.right;
        } else {
            m_searchPillLocal = D2D1::RectF(0, 0, 0, 0);
        }

        if (mediaW > 0.0f) {
            curX += 8.0f;
            m_mediaPillLocal = D2D1::RectF(curX, midY - 18.0f, curX + mediaW, midY + 18.0f);
            const float btnR = m_mediaPillLocal.right - 7.0f;
            m_mediaNextLocal = D2D1::RectF(btnR - 20.0f, midY - 11.0f, btnR, midY + 11.0f);
            m_mediaPlayLocal = D2D1::RectF(m_mediaNextLocal.left - 24.0f, midY - 12.0f, m_mediaNextLocal.left - 2.0f, midY + 12.0f);
            m_mediaPrevLocal = D2D1::RectF(m_mediaPlayLocal.left - 22.0f, midY - 11.0f, m_mediaPlayLocal.left - 2.0f, midY + 11.0f);
            curX = m_mediaPillLocal.right;
        } else {
            m_mediaPillLocal = D2D1::RectF(0, 0, 0, 0);
            m_mediaPrevLocal = D2D1::RectF(0, 0, 0, 0);
            m_mediaPlayLocal = D2D1::RectF(0, 0, 0, 0);
            m_mediaNextLocal = D2D1::RectF(0, 0, 0, 0);
        }

        if (metricsW > 0.0f) {
            curX += 8.0f;
            m_metricsPillLocal = D2D1::RectF(curX, midY - 14.0f, curX + metricsW, midY + 14.0f);
            curX = m_metricsPillLocal.right;
        } else {
            m_metricsPillLocal = D2D1::RectF(0, 0, 0, 0);
        }

        const float duoL = curX + 8.0f;
        m_duoPillLocal     = D2D1::RectF(duoL, pillTopD, duoL + duoSlotsW, pillBotD);
        m_clockPillLocal   = D2D1::RectF(m_duoPillLocal.right + 6.0f, pillTopD, m_unifiedPillLocal.right - 8.0f, pillBotD);
        m_rightPillLocal   = m_clockPillLocal;
        m_volumePillLocal  = D2D1::RectF(0, 0, 0, 0);
        m_trayChevronLocal = D2D1::RectF(0, 0, 0, 0);

        // 融合模式下同步启用 m_duoHitHwnd 覆盖 Duo 区域：原汁原味 0ms 点击响应 + 自动悬停展开/收起
        if (m_duoHitHwnd) {
            const int hx = m_bgWinX + static_cast<int>(std::lround(m_duoPillLocal.left * m_dpiScale));
            const int hy = m_bgWinY + static_cast<int>(std::lround(m_duoPillLocal.top * m_dpiScale));
            const int hw = std::max(1, static_cast<int>(std::lround((m_duoPillLocal.right - m_duoPillLocal.left) * m_dpiScale)));
            const int hh = std::max(1, static_cast<int>(std::lround((m_duoPillLocal.bottom - m_duoPillLocal.top) * m_dpiScale)));
            if (hx != m_lastDuoHitX || hy != m_lastDuoHitY || hw != m_lastDuoHitW || hh != m_lastDuoHitH || !IsWindowVisible(m_duoHitHwnd)) {
                m_lastDuoHitX = hx;
                m_lastDuoHitY = hy;
                m_lastDuoHitW = hw;
                m_lastDuoHitH = hh;
                SetWindowPos(m_duoHitHwnd, HWND_TOPMOST, hx, hy, hw, hh, SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
        }
    } else {
        // ===== 三岛分离布局：左岛 + 10 DIP + Duo 中岛 + 10 DIP + 时钟右岛 =====
        const float gapBetween = 10.0f;
        const float duoW = m_duoW;
        const float clockW = 84.0f;
        const float totalW = leftW + gapBetween + duoW + gapBetween + clockW;
        const float startX = padDip + (pillWDip - totalW) * 0.5f;

        m_leftPillLocal  = D2D1::RectF(startX, pillTopD, startX + leftW, pillBotD);
        const float duoX = startX + leftW + gapBetween;
        m_duoPillLocal   = D2D1::RectF(duoX, pillTopD, duoX + duoW, pillBotD);
        const float clockX = duoX + duoW + gapBetween;
        m_clockPillLocal = D2D1::RectF(clockX, pillTopD, clockX + clockW, pillBotD);
        m_rightPillLocal = m_clockPillLocal;
        m_unifiedPillLocal = D2D1::RectF(0, 0, 0, 0);

        if (m_duoHitHwnd) {
            const int hx = m_bgWinX + static_cast<int>(std::lround(m_duoPillLocal.left * m_dpiScale));
            const int hy = m_bgWinY + static_cast<int>(std::lround(m_duoPillLocal.top * m_dpiScale));
            const int hw = std::max(1, static_cast<int>(std::lround((m_duoPillLocal.right - m_duoPillLocal.left) * m_dpiScale)));
            const int hh = std::max(1, static_cast<int>(std::lround((m_duoPillLocal.bottom - m_duoPillLocal.top) * m_dpiScale)));
            if (hx != m_lastDuoHitX || hy != m_lastDuoHitY || hw != m_lastDuoHitW || hh != m_lastDuoHitH) {
                m_lastDuoHitX = hx;
                m_lastDuoHitY = hy;
                m_lastDuoHitW = hw;
                m_lastDuoHitH = hh;
                SetWindowPos(m_duoHitHwnd, HWND_TOPMOST, hx, hy, hw, hh, SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
        }
    }
    SyncBarHitWindow();

    m_rightPillScreen.left = m_bgWinX + static_cast<LONG>(std::lround(m_rightPillLocal.left * m_dpiScale));
    m_rightPillScreen.top = m_bgWinY + static_cast<LONG>(std::lround(m_rightPillLocal.top * m_dpiScale));
    m_rightPillScreen.right = m_bgWinX + static_cast<LONG>(std::lround(m_rightPillLocal.right * m_dpiScale));
    m_rightPillScreen.bottom = m_bgWinY + static_cast<LONG>(std::lround(m_rightPillLocal.bottom * m_dpiScale));

    const float rad = std::min(pillHDip * 0.5f, 26.0f);   // 胶囊圆角 26 DIP

    ID3D11Device* d3dDev = m_ctx->Graphics().D3DDevice();
    ID3D11DeviceContext* d3dCtx = m_ctx->Graphics().D3DContext();
    const bool hasGpuBackdrop = d3dDev && d3dCtx && EnsureLensTargets(static_cast<UINT>(m_bgW), static_cast<UINT>(m_bgH));
    if (hasGpuBackdrop) {
        // 节流至 ~30fps 更新局部 RawBackdropTex + Dual-Kawase 模糊底图，前景悬停/透镜仍保持 120-240Hz 零掉帧
        const ULONGLONG nowMs = GetTickCount64();
        const bool needBackdrop = (m_lastBackdropUpdateMs == 0) ||
                                  (nowMs - m_lastBackdropUpdateMs >= 33) ||
                                  !m_backdropCapture.RawBackdropSRV();
        if (needBackdrop) {
            m_lastBackdropUpdateMs = nowMs;
            const RECT barScreen{ m_bgWinX, m_bgWinY, m_bgWinX + m_bgW, m_bgWinY + m_bgH };
            m_backdropCapture.Update(
                d3dDev, d3dCtx,
                m_ctx->Graphics().RawWallpaperTexture(),
                m_monitorRect, barScreen,
                static_cast<UINT>(m_bgW), static_cast<UINT>(m_bgH));
            if (m_backdropCapture.RawBackdropSRV() && m_blurredBackdropRTV) {
                m_lensEffect.RunDualKawaseBlur(
                    d3dCtx, m_backdropCapture.RawBackdropSRV(),
                    m_blurredBackdropRTV.Get(),
                    static_cast<UINT>(m_bgW), static_cast<UINT>(m_bgH));
            }
        }
    }

    const bool useLensPipeline = m_lensEffect.IsActive() && hasGpuBackdrop && m_swapChainRTV;

    HRESULT hr = S_OK;
    if (useLensPipeline) {
        // Pass 1b: 渲染磨砂底座层与全部未选中态图标到 BaseBarTex (m_baseBarD2dBmp)
        m_lensPassSkipHoverIcon = (m_hoverItem >= 0 && !m_isDraggingBarItem);
        m_d2dContext->SetTarget(m_baseBarD2dBmp.Get());
        m_d2dContext->BeginDraw();
        m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
        m_d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

        if (isUnified) {
            DrawIslandGlass(m_unifiedPillLocal, rad, 1.0f);
        } else {
            DrawIslandGlass(m_leftPillLocal, rad, 1.0f);
            DrawIslandGlass(m_duoPillLocal, rad, 1.0f);
            DrawIslandGlass(m_clockPillLocal, rad, 1.0f);
        }
        DrawBarItems();
        hr = m_d2dContext->EndDraw();
        m_lensPassSkipHoverIcon = false;
        m_d2dContext->SetTarget(m_targetBitmap.Get());

        if (SUCCEEDED(hr) && m_backdropCapture.RawBackdropSRV() && m_baseBarSRV) {
            // 确定当前透镜对应的底座胶囊 SDF
            const bool onDuo = (!isUnified && m_hoverItem < 0 && m_duoTargetExpanded && m_duoHoverSlot >= 0);
            const D2D1_RECT_F activePill = isUnified ? m_unifiedPillLocal : (onDuo ? m_duoPillLocal : m_leftPillLocal);
            m_lensEffect.SetTargetSize(static_cast<UINT>(m_bgW), static_cast<UINT>(m_bgH));
            m_lensEffect.SetBaseCapsule(
                ((activePill.left + activePill.right) * 0.5f) * m_dpiScale,
                ((activePill.top + activePill.bottom) * 0.5f) * m_dpiScale,
                ((activePill.right - activePill.left) * 0.5f) * m_dpiScale,
                ((activePill.bottom - activePill.top) * 0.5f) * m_dpiScale,
                rad * m_dpiScale,
                m_dpiScale);

            // Pass 2a: LiquidGlass 2.0 电影级光学折射 HLSL 渲染到 SwapChain BackBuffer
            m_lensEffect.Render(
                d3dCtx,
                m_backdropCapture.RawBackdropSRV(),
                m_baseBarSRV.Get(),
                m_swapChainRTV.Get());

            // Pass 2b: 将当前悬停选中的前景图标以 1.06x 清晰锐利地叠绘在透镜最上层
            if (m_hoverItem >= 0 && !m_isDraggingBarItem) {
                m_d2dContext->SetTarget(m_targetBitmap.Get());
                m_d2dContext->BeginDraw();
                m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
                DrawForegroundHoveredIcon();
                hr = m_d2dContext->EndDraw();
            }
        }
    } else {
        m_d2dContext->SetTarget(m_targetBitmap.Get());
        m_d2dContext->BeginDraw();
        m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
        m_d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

        if (isUnified) {
            DrawIslandGlass(m_unifiedPillLocal, rad, 1.0f);
        } else {
            DrawIslandGlass(m_leftPillLocal, rad, 1.0f);
            DrawIslandGlass(m_duoPillLocal, rad, 1.0f);
            DrawIslandGlass(m_clockPillLocal, rad, 1.0f);
        }

        DrawBarItems();
        hr = m_d2dContext->EndDraw();
    }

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

} // namespace lg
