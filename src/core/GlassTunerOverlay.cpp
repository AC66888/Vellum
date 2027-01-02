#include "core/GlassTunerOverlay.h"
#include "core/AppContext.h"
#include "core/GlassBackdrop.h"

#include <dwmapi.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace lg {

namespace {

constexpr wchar_t kTunerClass[] = L"VellumLensTunerOverlay";
constexpr D2D1_RECT_F kCloseBtn = { 306.0f, 12.0f, 332.0f, 36.0f };
constexpr D2D1_RECT_F kTitleBar = { 0.0f, 0.0f, 302.0f, 44.0f };
constexpr D2D1_RECT_F kReloadBtn = { 16.0f, 396.0f, 146.0f, 430.0f };
constexpr D2D1_RECT_F kSaveBtn   = { 156.0f, 396.0f, 328.0f, 430.0f };

struct SliderSpec {
    const wchar_t* label;
    float minVal;
    float maxVal;
    const wchar_t* fmt;
    float GlassLensProfile::* member;
};

constexpr SliderSpec kSliders[9] = {
    { L"Bevel 宽",   2.0f,  36.0f, L"%.1f px", &GlassLensProfile::bevelWidthPx },
    { L"折射强度",   0.0f,  48.0f, L"%.1f px", &GlassLensProfile::refractStrengthPx },
    { L"中心放大",   1.00f, 1.20f, L"%.3fx",   &GlassLensProfile::centerZoom },
    { L"边缘色散",   0.00f, 0.50f, L"%.2f",    &GlassLensProfile::dispersionRatio },
    { L"上下探出",   0.0f,  14.0f, L"%.1f px", &GlassLensProfile::protrudePx },
    { L"高光强度",   0.00f, 1.80f, L"%.2f",    &GlassLensProfile::specularIntensity },
    { L"内槽暗度",   0.00f, 0.45f, L"%.2f",    &GlassLensProfile::innerTroughDarkness },
    { L"弹簧刚度",   100.f, 800.f, L"%.0f",    &GlassLensProfile::stiffness },
    { L"弹簧阻尼",   10.0f, 60.0f, L"%.1f",    &GlassLensProfile::damping },
};

D2D1_RECT_F GetSliderTrackRect(int idx) {
    const float y = 58.0f + static_cast<float>(idx) * 34.0f;
    return D2D1::RectF(104.0f, y + 6.0f, 272.0f, y + 26.0f);
}

bool PtInRectF(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

} // namespace

void GlassTunerOverlay::Bind(AppContext* ctx, LiquidGlassLensEffect* effect, std::function<void()> onChanged) {
    m_ctx = ctx;
    m_effect = effect;
    m_onChanged = std::move(onChanged);
}

void GlassTunerOverlay::Toggle() {
    if (m_open) {
        Close();
    } else {
        Open();
    }
}

bool GlassTunerOverlay::Open() {
    if (!m_ctx || !m_effect) {
        return false;
    }
    if (m_open && m_hwnd) {
        SetForegroundWindow(m_hwnd);
        return true;
    }
    m_toast.clear();
    HINSTANCE hInst = m_ctx->Instance();
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &GlassTunerOverlay::WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kTunerClass;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kTunerClass, L"Vellum 液态玻璃实时调参", WS_POPUP,
        0, 0, 100, 100, nullptr, nullptr, hInst, this);
    if (!m_hwnd) {
        return false;
    }
    m_ctx->ApplyCaptureAffinity(m_hwnd);
    const COLORREF noBorder = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_BORDER_COLOR, &noBorder, sizeof(noBorder));
    const DWM_WINDOW_CORNER_PREFERENCE noRound = DWMWCP_DONOTROUND;
    DwmSetWindowAttribute(m_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &noRound, sizeof(noRound));

    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);

    m_dpiScale = static_cast<float>(GetDpiForWindow(m_hwnd)) / 96.0f;
    m_widthPx = static_cast<int>(std::lround(kWinW * m_dpiScale));
    m_heightPx = static_cast<int>(std::lround(kWinH * m_dpiScale));
    m_posX = mi.rcWork.right - m_widthPx - static_cast<int>(std::lround(20.0f * m_dpiScale));
    m_posY = mi.rcWork.bottom - m_heightPx - static_cast<int>(std::lround(96.0f * m_dpiScale));

    if (!CreateResources()) {
        Close();
        return false;
    }

    m_open = true;
    SetWindowPos(m_hwnd, HWND_TOPMOST, m_posX, m_posY, m_widthPx, m_heightPx, SWP_SHOWWINDOW | SWP_NOACTIVATE);
    Render();
    return true;
}

void GlassTunerOverlay::Close() {
    m_open = false;
    m_draggingWin = false;
    m_draggingSlider = -1;
    ReleaseResources();
    if (m_hwnd) {
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
}

void GlassTunerOverlay::OnDisplayChanged() {
    if (m_open && m_hwnd && m_ctx) {
        m_ctx->ApplyCaptureAffinity(m_hwnd);
        Render();
    }
}

void GlassTunerOverlay::OnDeviceLost() {
    if (m_open) {
        Close();
    }
}

bool GlassTunerOverlay::CreateResources() {
    ReleaseResources();
    if (!m_ctx || !m_hwnd) {
        return false;
    }
    auto& g = m_ctx->Graphics();
    if (!g.CreateD2DDeviceContext(m_d2d) ||
        !g.CreateSwapChainForComposition(static_cast<UINT>(m_widthPx), static_cast<UINT>(m_heightPx), m_swapChain)) {
        return false;
    }
    Microsoft::WRL::ComPtr<IDXGISurface> surf;
    if (FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&surf)))) {
        return false;
    }
    const float dpi = 96.0f * m_dpiScale;
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi, dpi);
    if (FAILED(m_d2d->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &m_targetBmp))) {
        return false;
    }
    m_d2d->SetDpi(dpi, dpi);
    m_d2d->SetTarget(m_targetBmp.Get());

    IDCompositionDesktopDevice* dcomp = g.DCompDevice();
    if (!dcomp ||
        FAILED(dcomp->CreateTargetForHwnd(m_hwnd, TRUE, &m_dcompTarget)) ||
        FAILED(dcomp->CreateVisual(&m_dcompVisual)) ||
        FAILED(m_dcompVisual->SetContent(m_swapChain.Get())) ||
        FAILED(m_dcompTarget->SetRoot(m_dcompVisual.Get())) ||
        FAILED(dcomp->Commit())) {
        return false;
    }

    IDWriteFactory* dw = g.DWriteFactory();
    auto makeFmt = [&](float sz, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT al, Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) {
        if (FAILED(dw->CreateTextFormat(L"Segoe UI Variable", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                        DWRITE_FONT_STRETCH_NORMAL, sz, L"zh-CN", &out))) {
            dw->CreateTextFormat(L"Microsoft YaHei UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                 DWRITE_FONT_STRETCH_NORMAL, sz, L"zh-CN", &out);
        }
        if (out) {
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            out->SetTextAlignment(al);
            out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    };
    makeFmt(13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, m_titleFmt);
    makeFmt(12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, m_labelFmt);
    makeFmt(11.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_TRAILING, m_valFmt);
    makeFmt(12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, m_btnFmt);
    return true;
}

void GlassTunerOverlay::ReleaseResources() {
    m_btnFmt.Reset();
    m_valFmt.Reset();
    m_labelFmt.Reset();
    m_titleFmt.Reset();
    if (m_d2d) {
        m_d2d->SetTarget(nullptr);
    }
    m_targetBmp.Reset();
    m_dcompVisual.Reset();
    m_dcompTarget.Reset();
    m_swapChain.Reset();
    m_d2d.Reset();
}

void GlassTunerOverlay::Render() {
    if (!m_open || !m_d2d || !m_swapChain || !m_ctx || !m_effect) {
        return;
    }
    using Microsoft::WRL::ComPtr;
    const D2D1_RECT_F full = D2D1::RectF(0.0f, 0.0f, kWinW, kWinH);
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(full, kCorner, kCorner);

    m_d2d->BeginDraw();
    m_d2d->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    m_d2d->SetTransform(D2D1::Matrix3x2F::Identity());
    m_d2d->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    GlassBackdrop::DrawLiquidGlassSurface(
        m_d2d.Get(), m_ctx->Graphics().D2DFactory(),
        m_ctx->Graphics().BlurredWallpaper(), m_ctx->Graphics().WallpaperMonitorRect(),
        full, kCorner, static_cast<float>(m_posX), static_cast<float>(m_posY),
        m_dpiScale, 1.0f, false, false);

    ComPtr<ID2D1SolidColorBrush> veilBr, rimDarkBr, rimHiBr, fgBr, subBr, trackBr, accBr, accSoftBr, cardBr, hovBr, whiteBr, okBr;
    m_d2d->CreateSolidColorBrush(D2D1::ColorF(22.0f / 255.0f, 24.0f / 255.0f, 30.0f / 255.0f, 0.84f), &veilBr);
    m_d2d->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.45f), &rimDarkBr);
    m_d2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f), &rimHiBr);
    m_d2d->CreateSolidColorBrush(D2D1::ColorF(0xF5F7FA, 0.98f), &fgBr);
    m_d2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.68f), &subBr);
    m_d2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f), &trackBr);
    m_d2d->CreateSolidColorBrush(D2D1::ColorF(0x0A84FF, 0.98f), &accBr);
    m_d2d->CreateSolidColorBrush(D2D1::ColorF(0x0A84FF, 0.24f), &accSoftBr);
    m_d2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.07f), &cardBr);
    m_d2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.13f), &hovBr);
    m_d2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &whiteBr);
    m_d2d->CreateSolidColorBrush(D2D1::ColorF(0x34D399, 0.98f), &okBr);

    m_d2d->FillRoundedRectangle(rr, veilBr.Get());
    m_d2d->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, kWinW - 0.5f, kWinH - 0.5f), kCorner - 0.5f, kCorner - 0.5f), rimDarkBr.Get(), 1.0f);
    m_d2d->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(1.5f, 1.5f, kWinW - 1.5f, kWinH - 1.5f), kCorner - 1.5f, kCorner - 1.5f), rimHiBr.Get(), 0.75f);

    wchar_t hdr[64]{};
    swprintf_s(hdr, L"Vellum 液态玻璃调参  ·  %.2f ms", m_effect->LastGpuTimeMs());
    if (m_titleFmt) {
        m_d2d->DrawTextW(hdr, static_cast<UINT32>(wcslen(hdr)), m_titleFmt.Get(),
                         D2D1::RectF(16.0f, 10.0f, 300.0f, 38.0f), fgBr.Get());
    }
    m_d2d->FillRoundedRectangle(D2D1::RoundedRect(kCloseBtn, 8.0f, 8.0f),
                                PtInRectF(kCloseBtn, m_mouseX, m_mouseY) ? hovBr.Get() : cardBr.Get());
    if (m_btnFmt) {
        m_d2d->DrawTextW(L"×", 1, m_btnFmt.Get(), kCloseBtn, fgBr.Get());
    }

    const auto& prof = m_effect->Profile();
    for (int i = 0; i < 9; ++i) {
        const auto& sp = kSliders[i];
        const D2D1_RECT_F tr = GetSliderTrackRect(i);
        const float val = prof.*(sp.member);
        const float ratio = std::clamp((val - sp.minVal) / std::max(0.0001f, sp.maxVal - sp.minVal), 0.0f, 1.0f);
        const float cy = (tr.top + tr.bottom) * 0.5f;

        if (m_labelFmt) {
            m_d2d->DrawTextW(sp.label, static_cast<UINT32>(wcslen(sp.label)), m_labelFmt.Get(),
                             D2D1::RectF(16.0f, tr.top - 4.0f, 98.0f, tr.bottom + 4.0f), fgBr.Get());
        }
        m_d2d->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(tr.left, cy - 3.0f, tr.right, cy + 3.0f), 3.0f, 3.0f), trackBr.Get());
        const float fx = tr.left + ratio * (tr.right - tr.left);
        m_d2d->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(tr.left, cy - 3.0f, std::max(fx, tr.left + 6.0f), cy + 3.0f), 3.0f, 3.0f), accBr.Get());
        const float r = (m_draggingSlider == i || PtInRectF(tr, m_mouseX, m_mouseY)) ? 7.8f : 6.4f;
        m_d2d->FillEllipse(D2D1::Ellipse(D2D1::Point2F(fx, cy), r, r), whiteBr.Get());

        wchar_t vb[32]{};
        swprintf_s(vb, sp.fmt, val);
        if (m_valFmt) {
            m_d2d->DrawTextW(vb, static_cast<UINT32>(wcslen(vb)), m_valFmt.Get(),
                             D2D1::RectF(tr.right + 6.0f, tr.top - 4.0f, kWinW - 14.0f, tr.bottom + 4.0f), subBr.Get());
        }
    }

    if (!m_toast.empty() && m_labelFmt) {
        m_d2d->DrawTextW(m_toast.c_str(), static_cast<UINT32>(m_toast.size()), m_labelFmt.Get(),
                         D2D1::RectF(16.0f, 368.0f, kWinW - 16.0f, 390.0f), okBr.Get());
    }

    m_d2d->FillRoundedRectangle(D2D1::RoundedRect(kReloadBtn, 9.0f, 9.0f),
                                PtInRectF(kReloadBtn, m_mouseX, m_mouseY) ? hovBr.Get() : cardBr.Get());
    m_d2d->FillRoundedRectangle(D2D1::RoundedRect(kSaveBtn, 9.0f, 9.0f),
                                PtInRectF(kSaveBtn, m_mouseX, m_mouseY) ? accBr.Get() : accSoftBr.Get());
    if (m_btnFmt) {
        m_d2d->DrawTextW(L"热重载 HLSL", 7, m_btnFmt.Get(), kReloadBtn, fgBr.Get());
        m_d2d->DrawTextW(L"保存 glass_profile.json", 21, m_btnFmt.Get(), kSaveBtn, fgBr.Get());
    }

    if (SUCCEEDED(m_d2d->EndDraw())) {
        HRESULT hr = m_swapChain->Present(0, 0);
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
            m_ctx->HandleDeviceLost();
            return;
        }
        if (SUCCEEDED(hr)) {
            if (IDCompositionDesktopDevice* dcomp = m_ctx->Graphics().DCompDevice()) {
                dcomp->Commit();
            }
        }
    }
}

void GlassTunerOverlay::HandleSliderDrag(float dipX) {
    if (!m_effect || m_draggingSlider < 0 || m_draggingSlider >= 9) {
        return;
    }
    const auto& sp = kSliders[m_draggingSlider];
    const D2D1_RECT_F tr = GetSliderTrackRect(m_draggingSlider);
    const float t = std::clamp((dipX - tr.left) / std::max(1.0f, tr.right - tr.left), 0.0f, 1.0f);
    m_effect->Profile().*(sp.member) = sp.minVal + t * (sp.maxVal - sp.minVal);
    if (m_onChanged) {
        m_onChanged();
    }
    Render();
}

void GlassTunerOverlay::HandleClick(float dipX, float dipY) {
    if (PtInRectF(kCloseBtn, dipX, dipY)) {
        Close();
        return;
    }
    if (PtInRectF(kReloadBtn, dipX, dipY) && m_effect) {
        m_effect->TryHotReload(true);
        m_toast = L"已触发 HLSL / 参数热重载";
        if (m_onChanged) m_onChanged();
        Render();
        return;
    }
    if (PtInRectF(kSaveBtn, dipX, dipY) && m_effect) {
        m_toast = m_effect->SaveProfile() ? L"已保存至 glass_profile.json" : L"保存失败";
        Render();
        return;
    }
}

LRESULT CALLBACK GlassTunerOverlay::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    GlassTunerOverlay* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<GlassTunerOverlay*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<GlassTunerOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT GlassTunerOverlay::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_DPICHANGED: {
        const UINT newDpi = HIWORD(wParam);
        if (newDpi >= 72) {
            m_dpiScale = static_cast<float>(newDpi) / 96.0f;
            m_widthPx = static_cast<int>(std::lround(kWinW * m_dpiScale));
            m_heightPx = static_cast<int>(std::lround(kWinH * m_dpiScale));
            if (const auto* rc = reinterpret_cast<const RECT*>(lParam)) {
                m_posX = rc->left;
                m_posY = rc->top;
            }
            if (CreateResources()) {
                SetWindowPos(m_hwnd, HWND_TOPMOST, m_posX, m_posY, m_widthPx, m_heightPx, SWP_NOACTIVATE);
                Render();
            }
        }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        const float x = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        const float y = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        for (int i = 0; i < 9; ++i) {
            if (PtInRectF(GetSliderTrackRect(i), x, y)) {
                m_draggingSlider = i;
                SetCapture(m_hwnd);
                HandleSliderDrag(x);
                return 0;
            }
        }
        if (PtInRectF(kTitleBar, x, y)) {
            POINT pt{};
            GetCursorPos(&pt);
            m_draggingWin = true;
            m_dragOff.x = pt.x - m_posX;
            m_dragOff.y = pt.y - m_posY;
            SetCapture(m_hwnd);
            return 0;
        }
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (m_draggingWin) {
            POINT pt{};
            GetCursorPos(&pt);
            m_posX = pt.x - m_dragOff.x;
            m_posY = pt.y - m_dragOff.y;
            SetWindowPos(m_hwnd, HWND_TOPMOST, m_posX, m_posY, m_widthPx, m_heightPx, SWP_NOACTIVATE);
            Render();
            return 0;
        }
        m_mouseX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        m_mouseY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        if (m_draggingSlider >= 0) {
            HandleSliderDrag(m_mouseX);
        } else {
            Render();
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        if (m_draggingWin) {
            m_draggingWin = false;
            ReleaseCapture();
            return 0;
        }
        if (m_draggingSlider >= 0) {
            m_draggingSlider = -1;
            ReleaseCapture();
            return 0;
        }
        HandleClick(static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale,
                    static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale);
        return 0;
    }
    case WM_CAPTURECHANGED:
    case WM_CANCELMODE:
        m_draggingWin = false;
        m_draggingSlider = -1;
        return 0;
    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            Close();
            return 0;
        }
        break;
    case WM_CLOSE:
        Close();
        return 0;
    default:
        break;
    }
    return DefWindowProcW(m_hwnd, msg, wParam, lParam);
}

} // namespace lg
