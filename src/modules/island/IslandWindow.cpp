#include "modules/island/IslandWindow.h"
#include "core/AccountDialogs.h"
#include "core/AppContext.h"
#include "core/ClickAuditLog.h"
#include "core/MediaService.h"
#include "core/QuotaService.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>

namespace lg {

namespace {

constexpr wchar_t kIslandRenderClass[] = L"LiquidGlassDynamicIslandRenderV2";
constexpr wchar_t kIslandHitClass[] = L"LiquidGlassDynamicIslandHitV2";
constexpr float kPi = 3.14159265358979323846f;

// iOS 原生系统色板
const D2D1_COLOR_F kIosGreen  = D2D1::ColorF(0x30D158, 1.0f);
const D2D1_COLOR_F kIosBlue   = D2D1::ColorF(0x0A84FF, 1.0f);
const D2D1_COLOR_F kIosCyan   = D2D1::ColorF(0x64D2FF, 1.0f);
const D2D1_COLOR_F kIosOrange = D2D1::ColorF(0xFF9F0A, 1.0f);
const D2D1_COLOR_F kIosRed    = D2D1::ColorF(0xFF453A, 1.0f);
const D2D1_COLOR_F kIosPurple = D2D1::ColorF(0xBF5AF2, 1.0f);

constexpr const wchar_t* kTabNames[6] = {
    L"总览", L"音乐", L"剪贴板", L"待办", L"AI", L"邮件"
};

bool PtInRectF(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

float EaseOutCubic(float t) {
    const float u = 1.0f - std::clamp(t, 0.0f, 1.0f);
    return 1.0f - u * u * u;
}

float EaseInOutCubic(float t) {
    const float x = std::clamp(t, 0.0f, 1.0f);
    return (x < 0.5f) ? (4.0f * x * x * x) : (1.0f - std::pow(-2.0f * x + 2.0f, 3.0f) * 0.5f);
}

std::wstring FormatTimeSec(double sec) {
    const int total = std::max(0, static_cast<int>(std::floor(sec + 0.5)));
    const int mm = total / 60;
    const int ss = total % 60;
    wchar_t buf[16]{};
    swprintf_s(buf, L"%d:%02d", mm, ss);
    return buf;
}

std::wstring FlattenOneLine(const std::wstring& s, size_t maxLen = 72) {
    std::wstring out;
    out.reserve(std::min(s.size(), maxLen));
    for (wchar_t c : s) {
        if (c == L'\r' || c == L'\n' || c == L'\t') {
            if (!out.empty() && out.back() != L' ') {
                out.push_back(L' ');
            }
        } else {
            out.push_back(c);
        }
        if (out.size() >= maxLen) {
            break;
        }
    }
    return out;
}

std::wstring ExtractOtpCode(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    std::wstring lower = text;
    for (auto& c : lower) {
        if (c >= L'A' && c <= L'Z') {
            c = static_cast<wchar_t>(c - L'A' + L'a');
        }
    }
    const bool hasHint =
        lower.find(L"验证码") != std::wstring::npos ||
        lower.find(L"校验码") != std::wstring::npos ||
        lower.find(L"动态码") != std::wstring::npos ||
        lower.find(L"安全码") != std::wstring::npos ||
        lower.find(L"code") != std::wstring::npos ||
        lower.find(L"otp") != std::wstring::npos ||
        lower.find(L"verify") != std::wstring::npos ||
        lower.find(L"passcode") != std::wstring::npos;
    if (!hasHint) {
        return {};
    }
    for (size_t i = 0; i < text.size();) {
        if (text[i] >= L'0' && text[i] <= L'9') {
            size_t j = i;
            while (j < text.size() && text[j] >= L'0' && text[j] <= L'9') {
                ++j;
            }
            const size_t len = j - i;
            if (len >= 4 && len <= 8) {
                return text.substr(i, len);
            }
            i = j;
        } else {
            ++i;
        }
    }
    return {};
}

bool CopyTextToClipboard(HWND owner, const std::wstring& text) {
    if (text.empty() || !OpenClipboard(owner)) {
        return false;
    }
    EmptyClipboard();
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hMem) {
        void* ptr = GlobalLock(hMem);
        if (ptr) {
            std::memcpy(ptr, text.c_str(), bytes);
            GlobalUnlock(hMem);
            SetClipboardData(CF_UNICODETEXT, hMem);
        } else {
            GlobalFree(hMem);
        }
    }
    CloseClipboard();
    return true;
}

std::wstring ReadClipboardText(HWND owner) {
    std::wstring out;
    if (!OpenClipboard(owner)) {
        return out;
    }
    HANDLE hData = GetClipboardData(CF_UNICODETEXT);
    if (hData) {
        const wchar_t* ptr = static_cast<const wchar_t*>(GlobalLock(hData));
        if (ptr) {
            out = ptr;
            GlobalUnlock(hData);
        }
    }
    CloseClipboard();
    return out;
}

bool StepSpring240(SpringValue& s, float h, float stiffness, float damping, float epsVal = 0.01f, float epsVel = 0.02f) {
    const float acc = (s.target - s.value) * stiffness - s.velocity * damping;
    s.velocity += acc * h;
    s.value += s.velocity * h;
    if (std::fabs(s.target - s.value) <= epsVal && std::fabs(s.velocity) <= epsVel) {
        s.value = s.target;
        s.velocity = 0.0f;
        return false;
    }
    return true;
}

bool IsSpringSettled(const SpringValue& s, float epsVal = 0.01f, float epsVel = 0.02f) {
    return std::fabs(s.target - s.value) <= epsVal && std::fabs(s.velocity) <= epsVel;
}

void DrawBentoCard(
    ID2D1DeviceContext* dc,
    const D2D1_RECT_F& r,
    float radius,
    float alpha,
    bool highlighted = false,
    D2D1_COLOR_F accentGlow = D2D1::ColorF(0, 0, 0, 0))
{
    using Microsoft::WRL::ComPtr;
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, radius, radius);
    ComPtr<ID2D1SolidColorBrush> bg;
    const float fillA = (highlighted ? 0.085f : 0.055f) * alpha;
    if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, fillA), &bg))) {
        dc->FillRoundedRectangle(rr, bg.Get());
    }
    // 核心卡片左上角极克制 6%~9% 主题色径向氛围光晕
    if (accentGlow.a > 0.005f) {
        D2D1_GRADIENT_STOP gStops[2]{
            { 0.0f, D2D1::ColorF(accentGlow.r, accentGlow.g, accentGlow.b, accentGlow.a * alpha) },
            { 1.0f, D2D1::ColorF(accentGlow.r, accentGlow.g, accentGlow.b, 0.0f) }
        };
        ComPtr<ID2D1GradientStopCollection> gCol;
        ComPtr<ID2D1RadialGradientBrush> gBr;
        const float gw = std::max(40.0f, (r.right - r.left) * 0.55f);
        const float gh = std::max(32.0f, (r.bottom - r.top) * 0.85f);
        if (SUCCEEDED(dc->CreateGradientStopCollection(gStops, 2, &gCol)) &&
            SUCCEEDED(dc->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(D2D1::Point2F(r.left + 14.0f, r.top + 8.0f), D2D1::Point2F(0, 0), gw, gh),
                gCol.Get(), &gBr))) {
            dc->FillRoundedRectangle(rr, gBr.Get());
        }
    }
    // 顶部发丝渐变高光边（上 0.14 渐隐至下 0.015），彻底消除生硬均匀灰框
    D2D1_GRADIENT_STOP stops[2]{
        { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, (highlighted ? 0.20f : 0.14f) * alpha) },
        { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.015f * alpha) }
    };
    ComPtr<ID2D1GradientStopCollection> col;
    ComPtr<ID2D1LinearGradientBrush> rimBr;
    if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 2, &col)) &&
        SUCCEEDED(dc->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(D2D1::Point2F(r.left, r.top), D2D1::Point2F(r.left, r.bottom)),
            col.Get(), &rimBr))) {
        const D2D1_RECT_F inset = D2D1::RectF(r.left + 0.4f, r.top + 0.4f, r.right - 0.4f, r.bottom - 0.4f);
        dc->DrawRoundedRectangle(D2D1::RoundedRect(inset, std::max(1.0f, radius - 0.4f), std::max(1.0f, radius - 0.4f)),
                                 rimBr.Get(), 0.75f);
    }
}

void DrawCircleIconButton(ID2D1DeviceContext* dc, const D2D1_RECT_F& r, float alpha, bool undoArrow) {
    using Microsoft::WRL::ComPtr;
    const float cx = (r.left + r.right) * 0.5f;
    const float cy = (r.top + r.bottom) * 0.5f;
    const float rad = std::min(r.right - r.left, r.bottom - r.top) * 0.5f;
    ComPtr<ID2D1SolidColorBrush> bg, rim, fg;
    if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.085f * alpha), &bg))) {
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), bg.Get());
    }
    if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f * alpha), &rim))) {
        dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad - 0.4f, rad - 0.4f), rim.Get(), 0.75f);
    }
    if (!SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.82f * alpha), &fg))) {
        return;
    }
    // 精致矢量环形箭头（reset ↺ / undo ↶）
    const float ar = rad * 0.44f;
    ComPtr<ID2D1Factory> factory;
    dc->GetFactory(&factory);
    ComPtr<ID2D1PathGeometry> geo;
    ComPtr<ID2D1GeometrySink> sink;
    if (factory && SUCCEEDED(factory->CreatePathGeometry(&geo)) && SUCCEEDED(geo->Open(&sink))) {
        if (!undoArrow) {
            // 逆时针重置环 ↺
            sink->BeginFigure(D2D1::Point2F(cx - ar * 0.75f, cy - ar * 0.55f), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddArc(D2D1::ArcSegment(
                D2D1::Point2F(cx - ar * 0.95f, cy + ar * 0.2f),
                D2D1::SizeF(ar, ar), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_LARGE));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
        } else {
            // 简洁左弯撤销弧 ↶
            sink->BeginFigure(D2D1::Point2F(cx - ar * 0.85f, cy - ar * 0.1f), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddArc(D2D1::ArcSegment(
                D2D1::Point2F(cx + ar * 0.85f, cy + ar * 0.45f),
                D2D1::SizeF(ar * 0.95f, ar * 0.85f), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
        }
        sink->Close();
        dc->DrawGeometry(geo.Get(), fg.Get(), 1.35f);
    }
    // 箭头尖角
    const float ax = cx - ar * 0.85f;
    const float ay = undoArrow ? (cy - ar * 0.1f) : (cy - ar * 0.55f);
    dc->DrawLine(D2D1::Point2F(ax, ay), D2D1::Point2F(ax + 3.2f, ay - 1.2f), fg.Get(), 1.35f);
    dc->DrawLine(D2D1::Point2F(ax, ay), D2D1::Point2F(ax + 1.0f, ay + 3.0f), fg.Get(), 1.35f);
}

void DrawVectorPinIcon(ID2D1DeviceContext* dc, const D2D1_RECT_F& r, bool pinned, float alpha) {
    using Microsoft::WRL::ComPtr;
    const float cx = (r.left + r.right) * 0.5f;
    const float cy = (r.top + r.bottom) * 0.5f;
    const float rad = std::min(r.right - r.left, r.bottom - r.top) * 0.5f;

    // 极克制圆形底座 + 固定后微弱暖橙光晕
    if (pinned) {
        D2D1_GRADIENT_STOP stops[2]{
            { 0.0f, D2D1::ColorF(1.0f, 0.624f, 0.039f, 0.26f * alpha) },
            { 1.0f, D2D1::ColorF(1.0f, 0.624f, 0.039f, 0.0f) }
        };
        ComPtr<ID2D1GradientStopCollection> col;
        ComPtr<ID2D1RadialGradientBrush> halo;
        if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 2, &col)) &&
            SUCCEEDED(dc->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(D2D1::Point2F(cx, cy), D2D1::Point2F(0, 0), rad * 1.25f, rad * 1.25f),
                col.Get(), &halo))) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad * 1.2f, rad * 1.2f), halo.Get());
        }
    }
    ComPtr<ID2D1SolidColorBrush> bg, fg;
    if (SUCCEEDED(dc->CreateSolidColorBrush(
            pinned ? D2D1::ColorF(1.0f, 0.624f, 0.039f, 0.18f * alpha)
                   : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f * alpha), &bg))) {
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), bg.Get());
    }
    if (!SUCCEEDED(dc->CreateSolidColorBrush(
            pinned ? D2D1::ColorF(1.0f, 0.68f, 0.14f, 0.98f * alpha)
                   : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.58f * alpha), &fg))) {
        return;
    }

    D2D1::Matrix3x2F prevXf;
    dc->GetTransform(&prevXf);
    // 未固定 45° 斜置，固定后竖直 0°
    if (!pinned) {
        dc->SetTransform(D2D1::Matrix3x2F::Rotation(42.0f, D2D1::Point2F(cx, cy)) * prevXf);
    }
    // 矢量图钉：顶帽 + 钉身 + 底座翼 + 针尖
    const D2D1_ROUNDED_RECT capR = D2D1::RoundedRect(D2D1::RectF(cx - 3.2f, cy - 5.4f, cx + 3.2f, cy - 3.4f), 1.0f, 1.0f);
    const D2D1_ROUNDED_RECT bodyR = D2D1::RoundedRect(D2D1::RectF(cx - 2.1f, cy - 3.4f, cx + 2.1f, cy + 0.6f), 0.8f, 0.8f);
    const D2D1_ROUNDED_RECT flangeR = D2D1::RoundedRect(D2D1::RectF(cx - 4.4f, cy + 0.2f, cx + 4.4f, cy + 2.0f), 0.9f, 0.9f);
    if (pinned) {
        dc->FillRoundedRectangle(capR, fg.Get());
        dc->FillRoundedRectangle(bodyR, fg.Get());
        dc->FillRoundedRectangle(flangeR, fg.Get());
    } else {
        dc->DrawRoundedRectangle(capR, fg.Get(), 1.05f);
        dc->DrawRoundedRectangle(bodyR, fg.Get(), 1.05f);
        dc->DrawRoundedRectangle(flangeR, fg.Get(), 1.05f);
    }
    dc->DrawLine(D2D1::Point2F(cx, cy + 2.0f), D2D1::Point2F(cx, cy + 6.0f), fg.Get(), 1.3f);
    dc->SetTransform(prevXf);
}

void DrawActionPill(
    ID2D1DeviceContext* dc,
    const D2D1_RECT_F& r,
    const std::wstring& label,
    IDWriteTextFormat* fmt,
    D2D1_COLOR_F bgCol,
    D2D1_COLOR_F fgCol,
    float alpha)
{
    const float rad = (r.bottom - r.top) * 0.5f;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> bg, fg;
    bgCol.a *= alpha;
    fgCol.a *= alpha;
    if (SUCCEEDED(dc->CreateSolidColorBrush(bgCol, &bg))) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), bg.Get());
    }
    if (fmt && SUCCEEDED(dc->CreateSolidColorBrush(fgCol, &fg))) {
        dc->DrawTextW(label.c_str(), static_cast<UINT32>(label.size()), fmt, r, fg.Get());
    }
}

} // namespace

IslandWindow::~IslandWindow() {
    Destroy();
}

float IslandWindow::EffectiveScale() const {
    return std::clamp(m_uiScale, 0.8f, 1.4f);
}

float IslandWindow::SdRoundedBox(float px, float py, float halfW, float halfH, float radius) {
    const float rr = std::min(radius, std::min(halfW, halfH));
    const float qx = std::fabs(px) - (halfW - rr);
    const float qy = std::fabs(py) - (halfH - rr);
    const float ox = std::max(qx, 0.0f);
    const float oy = std::max(qy, 0.0f);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - rr;
}

D2D1_RECT_F IslandWindow::CurrentCapsuleRectDip() const {
    const float cx = kCanvasBaseW * 0.5f;
    const float halfW = std::max(44.0f, m_width.value * 0.5f);
    const float top = kCanvasTopPadDip + m_fullscreenSlideY.value;
    const float h = std::max(18.0f, m_height.value);
    return D2D1::RectF(cx - halfW, top, cx + halfW, top + h);
}

float IslandWindow::CurrentCapsuleRadiusDip() const {
    const float maxR = std::min(m_width.value, m_height.value) * 0.5f;
    return std::clamp(m_radius.value, 6.0f, std::max(6.0f, maxR));
}

D2D1_RECT_F IslandWindow::TargetCapsuleRectDip() const {
    const float cx = kCanvasBaseW * 0.5f;
    const float targetW = (m_state == IslandState::Expanded) ? kExpandedW : std::min(m_width.target, kMusicBarMaxW);
    const float targetH = (m_state == IslandState::Expanded) ? kExpandedH : ((m_state == IslandState::MusicBar) ? kMusicBarH : kCompactH);
    const float halfW = std::max(44.0f, targetW * 0.5f);
    const float top = kCanvasTopPadDip + m_fullscreenSlideY.target;
    const float h = std::max(18.0f, targetH);
    return D2D1::RectF(cx - halfW, top, cx + halfW, top + h);
}

float IslandWindow::TargetCapsuleRadiusDip() const {
    const float targetW = (m_state == IslandState::Expanded) ? kExpandedW : std::min(m_width.target, kMusicBarMaxW);
    const float targetH = (m_state == IslandState::Expanded) ? kExpandedH : ((m_state == IslandState::MusicBar) ? kMusicBarH : kCompactH);
    const float maxR = std::min(targetW, targetH) * 0.5f;
    return std::clamp(m_radius.target, 6.0f, std::max(6.0f, maxR));
}

bool IslandWindow::IsPointInCurrentCapsule(float dipX, float dipY) const {
    const D2D1_RECT_F r = CurrentCapsuleRectDip();
    const float cx = (r.left + r.right) * 0.5f;
    const float cy = (r.top + r.bottom) * 0.5f;
    const float hw = (r.right - r.left) * 0.5f;
    const float hh = (r.bottom - r.top) * 0.5f;
    return SdRoundedBox(dipX - cx, dipY - cy, hw, hh, CurrentCapsuleRadiusDip()) <= 0.0f;
}

bool IslandWindow::IsAltPassThroughActive() const {
    return (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
}

bool IslandWindow::Create(AppContext& ctx) {
    if (m_renderHwnd) {
        return true;
    }

    m_ctx = &ctx;
    m_isLightTheme = ctx.IsLightTheme();
    m_petEnabled = ctx.ConfigMgr().Config().islandPetEnabled;
    m_pinned = ctx.ConfigMgr().Config().islandPinned;
    m_uiScale = std::clamp(ctx.ConfigMgr().Config().islandScale, 0.8f, 1.4f);
    m_fullscreenHidden = ctx.IsFullscreen();
    m_lastCursorMoveMs = GetTickCount64();

    // 加载岛仔全能数据存储
    m_clipboard.Load();
    m_notes.Load();
    m_hydration.Load();
    m_hydration.EnsureToday();

    WNDCLASSEXW rc{};
    rc.cbSize = sizeof(rc);
    rc.lpfnWndProc = &IslandWindow::RenderWndProc;
    rc.hInstance = ctx.Instance();
    rc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    rc.lpszClassName = kIslandRenderClass;
    RegisterClassExW(&rc);

    WNDCLASSEXW hc{};
    hc.cbSize = sizeof(hc);
    hc.lpfnWndProc = &IslandWindow::HitWndProc;
    hc.hInstance = ctx.Instance();
    hc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    hc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    hc.lpszClassName = kIslandHitClass;
    RegisterClassExW(&hc);

    // 1. 纯渲染窗：WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT（严禁调用 SetLayeredWindowAttributes），实现 100% 跨进程鼠标穿透
    m_renderHwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT,
        kIslandRenderClass,
        L"LiquidGlassDynamicIslandRender",
        WS_POPUP,
        0, 0, 1, 1,
        nullptr, nullptr, ctx.Instance(), this);
    if (!m_renderHwnd) {
        return false;
    }

    // 2. 纯交互碰撞窗：WS_EX_LAYERED + alpha=1（肉眼全透但 100% 接收区域内所有鼠标/滚轮事件）+ SetWindowRgn 严格贴合胶囊
    m_hitHwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
        kIslandHitClass,
        L"LiquidGlassDynamicIslandHit",
        WS_POPUP,
        0, 0, 1, 1,
        nullptr, nullptr, ctx.Instance(), this);
    if (!m_hitHwnd) {
        Destroy();
        return false;
    }
    SetLayeredWindowAttributes(m_hitHwnd, 0, 1, LWA_ALPHA);

    RefreshDisplayGeometry();
    if (!CreateRenderResources() || !CreateTextFormats()) {
        Destroy();
        return false;
    }

    m_clipboard.AttachListener(m_renderHwnd);

    // 订阅 SMTC 媒体、AI 额度、邮件服务事件
    m_ctx->Media().AddListener(this, [this]() {
        OnMediaServiceUpdated();
    });
    m_ctx->Quota().AddListener(this, [this]() {
        m_dirty = true;
        if (m_ctx) m_ctx->RequestFrame();
    });
    m_ctx->Mail().AddListener(this, [this](const MailHeaderItem* newMail) {
        if (newMail) {
            const std::wstring otp = ExtractOtpCode(newMail->subject);
            if (!otp.empty()) {
                ShowToast(L"新邮件验证码 " + otp, 4500);
            } else {
                ShowToast(L"新邮件：" + FlattenOneLine(newMail->subject, 20), 3500);
            }
        }
        m_dirty = true;
        if (m_ctx) m_ctx->RequestFrame();
    });

    m_ctx->RegisterScreenshotYieldHandler(this, [this](HWND shotHwnd) {
        ApplyScreenshotYield(shotHwnd);
    });
    m_ctx->RegisterTransientPopupCloser(this, [this]() {
        if (m_state == IslandState::Expanded && !m_pinned) {
            RequestCollapseState();
        }
    });

    RefreshPowerStatus();
    RefreshCompactClockText();
    ScheduleMinuteClockTimer();
    SampleSystemPerformance();
    UpdateTargetState();

    m_width.Snap(m_width.target);
    m_height.Snap(m_height.target);
    m_radius.Snap(m_radius.target);
    m_compactAlpha.Snap(m_compactAlpha.target);
    m_musicBarAlpha.Snap(m_musicBarAlpha.target);
    m_expandedAlpha.Snap(m_expandedAlpha.target);
    m_fullscreenSlideY.Snap(m_fullscreenHidden ? -(kExpandedH + 40.0f) : 0.0f);
    m_altAlpha.Snap(1.0f);
    m_tabPillX.Snap(TabRect(D2D1::RectF(0, 0, kExpandedW, kExpandedH), static_cast<int>(m_activeTab)).left);

    if (m_petEnabled) {
        RegisterMouseRawInput(true);
        ScheduleNextPetBlink();
    }

    if (!m_fullscreenHidden) {
        ShowWindow(m_renderHwnd, SW_SHOWNOACTIVATE);
        SyncIslandHitRegion(true);
        ShowWindow(m_hitHwnd, SW_SHOWNOACTIVATE);
        SetWindowPos(m_hitHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        SetWindowPos(m_renderHwnd, m_hitHwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }

    ClickAuditLog::Instance().LogWindowState("IslandRenderHwnd", m_renderHwnd,
        m_fullscreenHidden ? "fsHidden=1" : "fsHidden=0");
    ClickAuditLog::Instance().LogWindowState("IslandHitHwnd", m_hitHwnd,
        m_altPassThrough ? "altPass=1" : "altPass=0");
    ClickAuditLog::Instance().AuditVisibleClickableWindows("IslandInit");
    AuditIslandPassThrough("IslandInit");

    m_dirty = true;
    m_ctx->RequestFrame();
    return true;
}

void IslandWindow::Destroy() {
    if (m_ctx) {
        m_ctx->Media().RemoveListener(this);
        m_ctx->Quota().RemoveListener(this);
        m_ctx->Mail().RemoveListener(this);
        m_ctx->UnregisterScreenshotYieldHandler(this);
        m_ctx->UnregisterTransientPopupCloser(this);
    }

    if (m_renderHwnd) {
        m_clipboard.DetachListener(m_renderHwnd);
        KillTimer(m_renderHwnd, kTimerHoverExpand);
        KillTimer(m_renderHwnd, kTimerHoverOutGrace);
        KillTimer(m_renderHwnd, kTimerMinuteClock);
        KillTimer(m_renderHwnd, kTimerPetBlink);
        KillTimer(m_renderHwnd, kTimerDoubleBlink);
        KillTimer(m_renderHwnd, kTimerIdleSuspend);
        KillTimer(m_renderHwnd, kTimerAltPoll);
        KillTimer(m_renderHwnd, kTimerSysPerf);
        KillTimer(m_renderHwnd, kTimerFocusTick);
        KillTimer(m_renderHwnd, kTimerToastClear);
        KillTimer(m_renderHwnd, kTimerExpandGuard);
        KillTimer(m_renderHwnd, kTimerClipboardDebounce);
        RegisterMouseRawInput(false);
    }

    ReleaseRenderResources();
    m_compactTextFmt.Reset();
    m_lyricBarFmt.Reset();
    m_tabFmt.Reset();
    m_bigClockFmt.Reset();
    m_titleFmt.Reset();
    m_bodyFmt.Reset();
    m_subFmt.Reset();
    m_centerBoldFmt.Reset();
    m_centerSubFmt.Reset();
    m_microFmt.Reset();

    if (m_hitHwnd) {
        DestroyWindow(m_hitHwnd);
        m_hitHwnd = nullptr;
    }
    if (m_renderHwnd) {
        DestroyWindow(m_renderHwnd);
        m_renderHwnd = nullptr;
    }
    m_lastHitX = m_lastHitY = m_lastHitW = m_lastHitH = m_lastHitR = 0;
    m_hitPassThroughApplied = false;
    m_ctx = nullptr;
}

bool IslandWindow::CreateRenderResources() {
    if (!m_ctx || !m_renderHwnd || m_overlayW <= 0 || m_overlayH <= 0) {
        return false;
    }
    auto& gfx = m_ctx->Graphics();
    IDCompositionDesktopDevice* dcomp = gfx.DCompDevice();
    if (!dcomp) {
        return false;
    }
    if (!gfx.CreateD2DDeviceContext(m_d2dContext)) {
        return false;
    }
    if (!gfx.CreateSwapChainForComposition(
            static_cast<UINT>(m_overlayW),
            static_cast<UINT>(m_overlayH),
            m_swapChain)) {
        return false;
    }
    if (FAILED(dcomp->CreateTargetForHwnd(m_renderHwnd, TRUE, &m_dcompTarget)) ||
        FAILED(dcomp->CreateVisual(&m_dcompVisual)) ||
        FAILED(m_dcompVisual->SetContent(m_swapChain.Get())) ||
        FAILED(m_dcompTarget->SetRoot(m_dcompVisual.Get()))) {
        return false;
    }
    dcomp->Commit();
    // 启动阶段预编译 Tab 液态玻璃折射 Shader，彻底消除首次展开灵动岛时 180ms 同步编译卡顿
    if (!m_tabLensInited && gfx.D3DDevice()) {
        m_tabLensInited = m_tabLensEffect.Initialize(gfx.D3DDevice());
        if (m_tabLensInited) {
            auto& p = m_tabLensEffect.Profile();
            p.stiffness = 360.0f;
            p.damping = 24.0f;
            p.bevelWidthPx = 12.0f;
            p.refractStrengthPx = 18.0f;
            p.centerZoom = 1.08f;
            p.dispersionRatio = 0.16f;
            p.protrudePx = 3.5f;
            p.specularIntensity = 1.08f;
            p.innerTroughDarkness = 0.14f;
        }
    }
    return BindBackBuffer();
}

void IslandWindow::ReleaseRenderResources() {
    ReleaseExpandedCache();
    ReleaseTabStripTextures();
    m_tabLensEffect.Shutdown();
    m_tabLensInited = false;
    if (m_d2dContext) {
        m_d2dContext->SetTarget(nullptr);
    }
    m_targetBitmap.Reset();
    m_hitDcompTarget.Reset();
    m_dcompVisual.Reset();
    m_dcompTarget.Reset();
    m_swapChain.Reset();
    m_d2dContext.Reset();
}

bool IslandWindow::BindBackBuffer() {
    if (!m_swapChain || !m_d2dContext) {
        return false;
    }
    m_d2dContext->SetTarget(nullptr);
    m_targetBitmap.Reset();

    Microsoft::WRL::ComPtr<IDXGISurface> surface;
    if (FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&surface)))) {
        return false;
    }
    const float dpi = 96.0f * m_dpiScale * EffectiveScale();
    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi, dpi);
    if (FAILED(m_d2dContext->CreateBitmapFromDxgiSurface(surface.Get(), &props, &m_targetBitmap))) {
        return false;
    }
    m_d2dContext->SetDpi(dpi, dpi);
    m_d2dContext->SetTarget(m_targetBitmap.Get());
    return true;
}

bool IslandWindow::EnsureExpandedCache(UINT widthPx, UINT heightPx) {
    if (!m_ctx || !m_d2dContext || widthPx == 0 || heightPx == 0) {
        return false;
    }
    if (m_expandedCacheTex && m_expandedCacheD2dBmp &&
        m_expandedCacheW == widthPx && m_expandedCacheH == heightPx) {
        return true;
    }
    ReleaseExpandedCache();

    ID3D11Device* dev = m_ctx->Graphics().D3DDevice();
    if (!dev) {
        return false;
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = widthPx;
    td.Height = heightPx;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    const float dpi = 96.0f * m_dpiScale * EffectiveScale();
    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi, dpi);

    Microsoft::WRL::ComPtr<IDXGISurface> surf;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &m_expandedCacheTex)) ||
        FAILED(m_expandedCacheTex.As(&surf)) ||
        FAILED(m_d2dContext->CreateBitmapFromDxgiSurface(surf.Get(), &props, &m_expandedCacheD2dBmp))) {
        ReleaseExpandedCache();
        return false;
    }
    m_expandedCacheW = widthPx;
    m_expandedCacheH = heightPx;
    return true;
}

void IslandWindow::ReleaseExpandedCache() {
    if (m_d2dContext) {
        m_d2dContext->SetTarget(m_targetBitmap.Get());
    }
    m_expandedCacheD2dBmp.Reset();
    m_expandedCacheTex.Reset();
    m_expandedCacheW = 0;
    m_expandedCacheH = 0;
}

bool IslandWindow::EnsureTabStripTextures(UINT widthPx, UINT heightPx) {
    if (!m_ctx || !m_d2dContext || widthPx == 0 || heightPx == 0) {
        return false;
    }
    ID3D11Device* d3d = m_ctx->Graphics().D3DDevice();
    if (!d3d) {
        return false;
    }
    if (m_tabStripTex && m_tabStripSRV && m_tabStripD2dBmp &&
        m_tabLensOutTex && m_tabLensOutRTV && m_tabLensOutD2dBmp &&
        m_tabStripW == widthPx && m_tabStripH == heightPx) {
        return true;
    }
    ReleaseTabStripTextures();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = widthPx;
    td.Height = heightPx;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    const float effDpi = 96.0f * m_dpiScale * EffectiveScale();
    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        effDpi, effDpi);

    Microsoft::WRL::ComPtr<IDXGISurface> srcSurf, outSurf;
    if (FAILED(d3d->CreateTexture2D(&td, nullptr, &m_tabStripTex)) ||
        FAILED(d3d->CreateShaderResourceView(m_tabStripTex.Get(), nullptr, &m_tabStripSRV)) ||
        FAILED(m_tabStripTex.As(&srcSurf)) ||
        FAILED(m_d2dContext->CreateBitmapFromDxgiSurface(srcSurf.Get(), &props, &m_tabStripD2dBmp)) ||
        FAILED(d3d->CreateTexture2D(&td, nullptr, &m_tabLensOutTex)) ||
        FAILED(d3d->CreateRenderTargetView(m_tabLensOutTex.Get(), nullptr, &m_tabLensOutRTV)) ||
        FAILED(m_tabLensOutTex.As(&outSurf)) ||
        FAILED(m_d2dContext->CreateBitmapFromDxgiSurface(outSurf.Get(), &props, &m_tabLensOutD2dBmp))) {
        ReleaseTabStripTextures();
        return false;
    }
    m_tabStripW = widthPx;
    m_tabStripH = heightPx;
    if (!m_tabLensInited) {
        m_tabLensInited = m_tabLensEffect.Initialize(d3d);
        if (m_tabLensInited) {
            auto& p = m_tabLensEffect.Profile();
            p.stiffness = 360.0f;
            p.damping = 24.0f;
            p.bevelWidthPx = 12.0f;
            p.refractStrengthPx = 18.0f;
            p.centerZoom = 1.08f;
            p.dispersionRatio = 0.16f;
            p.protrudePx = 3.5f;
            p.specularIntensity = 1.08f;
            p.innerTroughDarkness = 0.14f;
        }
    }
    return true;
}

void IslandWindow::ReleaseTabStripTextures() {
    m_tabLensOutD2dBmp.Reset();
    m_tabLensOutRTV.Reset();
    m_tabLensOutTex.Reset();
    m_tabStripD2dBmp.Reset();
    m_tabStripSRV.Reset();
    m_tabStripTex.Reset();
    m_tabStripW = 0;
    m_tabStripH = 0;
    m_tabLensReady = false;
}

void IslandWindow::RenderTabStripWithLens(float totalScale) {
    m_tabLensReady = false;
    if (!m_ctx || !m_d2dContext) {
        return;
    }
    constexpr float kStripLeft = 8.0f;
    constexpr float kStripTop = 4.0f;
    const float kStripW = kExpandedW - 48.0f;
    constexpr float kStripH = 40.0f;
    const UINT pxW = std::max(1u, static_cast<UINT>(std::lround(kStripW * totalScale)));
    const UINT pxH = std::max(1u, static_cast<UINT>(std::lround(kStripH * totalScale)));
    if (!EnsureTabStripTextures(pxW, pxH)) {
        return;
    }

    // Step A: 仅将顶部 Tab 栏区域（纯黑 OLED 底板 + 轨道 + 全部 Tab 文字）绘制到局部离屏纹理，零桌面抓屏
    m_d2dContext->SetTarget(m_tabStripD2dBmp.Get());
    m_d2dContext->BeginDraw();
    m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
    m_d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    const D2D1_RECT_F cardLocal = D2D1::RectF(-kStripLeft, -kStripTop, kExpandedW - kStripLeft, kExpandedH - kStripTop);
    const D2D1_RECT_F segBg = D2D1::RectF(cardLocal.left + 14.0f, cardLocal.top + 8.0f, cardLocal.right - 44.0f, cardLocal.top + 40.0f);

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> baseOledBr, trackBr, txtBr;
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.024f, 0.024f, 0.031f, 1.0f), &baseOledBr);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.055f), &trackBr);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.72f), &txtBr);
    if (baseOledBr) {
        m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(segBg, 16.0f, 16.0f), baseOledBr.Get());
    }
    if (trackBr) {
        m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(segBg, 16.0f, 16.0f), trackBr.Get());
    }
    if (m_tabFmt && txtBr) {
        for (int i = 0; i < kTabCount; ++i) {
            const D2D1_RECT_F tr = TabRect(cardLocal, i);
            m_d2dContext->DrawTextW(kTabNames[i], static_cast<UINT32>(wcslen(kTabNames[i])),
                                    m_tabFmt.Get(), tr, txtBr.Get());
        }
    }
    if (FAILED(m_d2dContext->EndDraw())) {
        return;
    }

    // Step B: 复用底栏同款 LiquidGlassLensEffect 对局部 Tab 纹理做真实 SDF 曲面折射 + 色散 + 菲涅尔高光
    ID3D11DeviceContext* d3dCtx = m_ctx->Graphics().D3DContext();
    if (!d3dCtx || !m_tabLensInited || !m_tabLensEffect.IsActive()) {
        return;
    }
    const float segCxPx = ((segBg.left + segBg.right) * 0.5f) * totalScale;
    const float segCyPx = ((segBg.top + segBg.bottom) * 0.5f) * totalScale;
    const float segHalfWPx = ((segBg.right - segBg.left) * 0.5f) * totalScale;
    const float segHalfHPx = ((segBg.bottom - segBg.top) * 0.5f) * totalScale;
    m_tabLensEffect.SetTargetSize(pxW, pxH);
    m_tabLensEffect.SetBaseCapsule(segCxPx, segCyPx, segHalfWPx, segHalfHPx, 16.0f * totalScale, totalScale);
    m_tabLensEffect.Render(d3dCtx, m_tabStripSRV.Get(), m_tabStripSRV.Get(), m_tabLensOutRTV.Get());
    // 关键：必须立刻解绑 outRTV，否则 D2D DrawBitmap(m_tabLensOutD2dBmp) 触发 D3D11 RTV/SRV 冲突导致液态玻璃胶囊完全不可见！
    ID3D11RenderTargetView* nullRtv[1] = { nullptr };
    d3dCtx->OMSetRenderTargets(1, nullRtv, nullptr);
    m_tabLensReady = true;
}

bool IslandWindow::CreateTextFormats() {
    if (!m_ctx) {
        return false;
    }
    IDWriteFactory* dw = m_ctx->Graphics().DWriteFactory();
    if (!dw) {
        return false;
    }

    auto makeFmt = [&](float size, DWRITE_FONT_WEIGHT weight, DWRITE_TEXT_ALIGNMENT align,
                       Microsoft::WRL::ComPtr<IDWriteTextFormat>& out, bool ellipsis = true) -> bool {
        out.Reset();
        if (FAILED(dw->CreateTextFormat(L"Segoe UI Variable Text", nullptr, weight,
                                        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                        size, L"zh-CN", &out))) {
            if (FAILED(dw->CreateTextFormat(L"Segoe UI", nullptr, weight,
                                            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                            size, L"zh-CN", &out))) {
                return false;
            }
        }
        out->SetTextAlignment(align);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        if (ellipsis) {
            Microsoft::WRL::ComPtr<IDWriteInlineObject> sign;
            if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(out.Get(), &sign))) {
                DWRITE_TRIMMING trim{};
                trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
                out->SetTrimming(&trim, sign.Get());
            }
        } else {
            DWRITE_TRIMMING noTrim{};
            noTrim.granularity = DWRITE_TRIMMING_GRANULARITY_NONE;
            out->SetTrimming(&noTrim, nullptr);
        }
        return true;
    };

    // 大号时钟 / 倒计时改用 Segoe UI Variable Display SemiBold，摒弃笨重加粗字体
    auto makeDisplayFmt = [&](float size, Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) -> bool {
        out.Reset();
        if (FAILED(dw->CreateTextFormat(L"Segoe UI Variable Display", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                        size, L"zh-CN", &out))) {
            return makeFmt(size, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, out);
        }
        out->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        return true;
    };

    // Windows 11 原生 Segoe Fluent Icons 字体格式（\uE718 图钉 / \uE72C 刷新 / \uE710 添加 / \uE74D 删除等）
    m_iconFmt.Reset();
    if (FAILED(dw->CreateTextFormat(L"Segoe Fluent Icons", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                    DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                    12.0f, L"", &m_iconFmt))) {
        dw->CreateTextFormat(L"Segoe MDL2 Assets", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                             DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                             12.0f, L"", &m_iconFmt);
    }
    if (m_iconFmt) {
        m_iconFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        m_iconFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }

    return makeFmt(12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, m_compactTextFmt) &&
           makeFmt(11.8f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, m_lyricBarFmt, false) &&
           makeFmt(11.2f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, m_tabFmt) &&
           makeDisplayFmt(26.0f, m_bigClockFmt) &&
           makeFmt(13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, m_titleFmt) &&
           makeFmt(11.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, m_bodyFmt) &&
           makeFmt(11.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, m_subFmt) &&
           makeFmt(11.8f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, m_centerBoldFmt) &&
           makeFmt(10.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, m_centerSubFmt) &&
           makeFmt(10.2f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, m_microFmt);
}

void IslandWindow::RefreshDisplayGeometry() {
    HMONITOR mon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(mon, &mi)) {
        m_monitorRect = mi.rcMonitor;
    } else {
        m_monitorRect = RECT{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    }
    UINT dpi = m_renderHwnd ? GetDpiForWindow(m_renderHwnd) : 96u;
    m_dpiScale = std::max(1.0f, static_cast<float>(dpi) / 96.0f);
    PlaceOverlay();
}

void IslandWindow::PlaceOverlay() {
    if (!m_renderHwnd) {
        return;
    }
    const float totalScale = m_dpiScale * EffectiveScale();
    const int newW = std::max(1, static_cast<int>(std::lround(kCanvasBaseW * totalScale)));
    const int newH = std::max(1, static_cast<int>(std::lround(kCanvasBaseH * totalScale)));
    const int monW = m_monitorRect.right - m_monitorRect.left;

    const int newX = m_monitorRect.left + (monW - newW) / 2;
    const int newY = m_monitorRect.top + static_cast<int>(std::lround((kTopMarginDip - kCanvasTopPadDip) * totalScale));

    const bool sizeChanged = (newW != m_overlayW || newH != m_overlayH);
    m_overlayX = newX;
    m_overlayY = newY;
    m_overlayW = newW;
    m_overlayH = newH;

    UINT flags = SWP_NOACTIVATE | SWP_NOOWNERZORDER;
    if (m_screenshotYielded) {
        flags |= SWP_NOZORDER;
    }
    SetWindowPos(m_renderHwnd, m_screenshotYielded ? HWND_NOTOPMOST : HWND_TOPMOST,
                 m_overlayX, m_overlayY, m_overlayW, m_overlayH, flags);
    if (m_hitHwnd && !m_screenshotYielded) {
        SetWindowPos(m_hitHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        SetWindowPos(m_renderHwnd, m_hitHwnd, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }

    if (sizeChanged && m_swapChain && m_d2dContext) {
        ReleaseExpandedCache();
        m_d2dContext->SetTarget(nullptr);
        m_targetBitmap.Reset();
        if (SUCCEEDED(m_swapChain->ResizeBuffers(0, static_cast<UINT>(m_overlayW), static_cast<UINT>(m_overlayH),
                                                 DXGI_FORMAT_UNKNOWN, 0))) {
            BindBackBuffer();
        }
    }
    SyncIslandHitRegion(true);
    m_dirty = true;
}

void IslandWindow::SyncIslandHitRegion(bool force) {
    if (!m_hitHwnd) {
        return;
    }
    // 全屏隐藏、截图退让或 Alt 穿透时，必须直接 SW_HIDE 彻底撤销碰撞窗，绝不留透明拦截层
    if (m_fullscreenHidden || m_altPassThrough || m_screenshotYielded) {
        if (IsWindowVisible(m_hitHwnd)) {
            ShowWindow(m_hitHwnd, SW_HIDE);
            ClickAuditLog::Instance().Log("IslandHitResize", "state=%d hidden=1 (fs=%d alt=%d shot=%d)",
                                          static_cast<int>(m_state),
                                          m_fullscreenHidden ? 1 : 0,
                                          m_altPassThrough ? 1 : 0,
                                          m_screenshotYielded ? 1 : 0);
        }
        return;
    }
    if (!IsWindowVisible(m_hitHwnd)) {
        ShowWindow(m_hitHwnd, SW_SHOWNOACTIVATE);
    }

    // 严格按当前可见胶囊精确边界（零外阴影留白）同步碰撞窗：
    // 收起态(state=0/1)当毫秒立刻缩回小胶囊，展开态(state=2)严格匹配可见黑卡尺寸
    const D2D1_RECT_F cap = TargetCapsuleRectDip();
    const float totalScale = m_dpiScale * EffectiveScale();
    const int hx = m_overlayX + static_cast<int>(std::lround(cap.left * totalScale));
    const int hy = m_overlayY + static_cast<int>(std::lround(cap.top * totalScale));
    int hw = std::max(1, static_cast<int>(std::lround((cap.right - cap.left) * totalScale)));
    int hh = std::max(1, static_cast<int>(std::lround((cap.bottom - cap.top) * totalScale)));
    const int hr = std::max(1, static_cast<int>(std::lround(TargetCapsuleRadiusDip() * totalScale)));

    if (m_state != IslandState::Expanded) {
        const int maxCollapsedW = std::max(1, static_cast<int>(std::lround(kMusicBarMaxW * totalScale)));
        const int maxCollapsedH = std::max(1, static_cast<int>(std::lround(kMusicBarH * totalScale)));
        hw = std::min(hw, maxCollapsedW);
        hh = std::min(hh, maxCollapsedH);
    }

    // 严格脏值去重：即便 force=true，若矩形、圆角与可见态完全未变则直接返回，杜绝 1~2ms 内重复调 SetWindowPos/SetWindowRgn
    const bool alreadyVisible = IsWindowVisible(m_hitHwnd) != FALSE;
    if (alreadyVisible && hx == m_lastHitX && hy == m_lastHitY && hw == m_lastHitW && hh == m_lastHitH && hr == m_lastHitR) {
        return;
    }
    const bool shapeChanged = force || (hw != m_lastHitW || hh != m_lastHitH || hr != m_lastHitR);
    const bool stateChanged = (m_lastLoggedHitState != static_cast<int>(m_state));
    m_lastHitX = hx;
    m_lastHitY = hy;
    m_lastHitW = hw;
    m_lastHitH = hh;
    m_lastHitR = hr;

    SetWindowPos(m_hitHwnd, nullptr, hx, hy, hw, hh, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    if (m_renderHwnd && !m_screenshotYielded) {
        SetWindowPos(m_renderHwnd, m_hitHwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }

    if (shapeChanged) {
        HRGN rgn = CreateRoundRectRgn(0, 0, hw + 1, hh + 1, hr * 2, hr * 2);
        if (rgn) {
            if (!SetWindowRgn(m_hitHwnd, rgn, TRUE)) {
                DeleteObject(rgn);
            }
        }
    }
    if (force || stateChanged || shapeChanged) {
        m_lastLoggedHitState = static_cast<int>(m_state);
        ClickAuditLog::Instance().Log("IslandHitResize", "state=%d rect=(%d,%d,%dx%d) r=%d",
                                      static_cast<int>(m_state), hx, hy, hw, hh, hr);
    }
}

void IslandWindow::AuditIslandPassThrough(const char* reason) const {
    const DWORD selfPid = GetCurrentProcessId();
    const POINT pts[2] = { POINT{ 1000, 220 }, POINT{ 1500, 220 } };
    for (const POINT& pt : pts) {
        HWND hit = WindowFromPoint(pt);
        DWORD pid = 0;
        wchar_t cls[96]{};
        if (hit) {
            GetWindowThreadProcessId(hit, &pid);
            GetClassNameW(hit, cls, ARRAYSIZE(cls));
        }
        const int pass = (pid != selfPid) ? 1 : 0;
        ClickAuditLog::Instance().Log(
            "HIT_PASS_TEST",
            "reason=%s pt=(%ld,%ld) hwnd=0x%p pid=%lu selfPid=%lu class=%ls PASS=%d",
            reason ? reason : "", pt.x, pt.y, static_cast<void*>(hit),
            static_cast<unsigned long>(pid), static_cast<unsigned long>(selfPid),
            cls[0] ? cls : L"(null)", pass);
    }
}

void IslandWindow::SetHitWindowPassThrough(bool passThrough) {
    if (!m_hitHwnd || m_hitPassThroughApplied == passThrough) {
        return;
    }
    m_hitPassThroughApplied = passThrough;
    LONG_PTR ex = GetWindowLongPtrW(m_hitHwnd, GWL_EXSTYLE);
    if (passThrough) {
        ex |= WS_EX_TRANSPARENT;
    } else {
        ex &= ~WS_EX_TRANSPARENT;
    }
    SetWindowLongPtrW(m_hitHwnd, GWL_EXSTYLE, ex);
}

void IslandWindow::ApplyUiScale() {
    if (!m_ctx) return;
    m_uiScale = std::clamp(m_ctx->ConfigMgr().Config().islandScale, 0.8f, 1.4f);
    PlaceOverlay();
    m_ctx->RequestFrame();
}

void IslandWindow::ApplyEdgeFromConfig() {
    PlaceOverlay();
    if (m_ctx) m_ctx->RequestFrame();
}

void IslandWindow::RefreshTheme(bool isLightTheme) {
    m_isLightTheme = isLightTheme;
    m_dirty = true;
    if (m_ctx) m_ctx->RequestFrame();
}

void IslandWindow::SetPetEnabled(bool enabled) {
    m_petEnabled = enabled;
    RegisterMouseRawInput(enabled);
    if (enabled) {
        ScheduleNextPetBlink();
    } else if (m_renderHwnd) {
        KillTimer(m_renderHwnd, kTimerPetBlink);
        KillTimer(m_renderHwnd, kTimerDoubleBlink);
        m_petBlinking = false;
        m_petBlinkClosure = 0.0f;
    }
    UpdateTargetState();
    m_dirty = true;
    if (m_ctx) m_ctx->RequestFrame();
}

void IslandWindow::SetFullscreenHidden(bool hidden) {
    if (m_fullscreenHidden == hidden) {
        return;
    }
    m_fullscreenHidden = hidden;
    if (hidden) {
        if (m_state == IslandState::Expanded) {
            RequestCollapseState();
        }
        if (m_hitHwnd) {
            ShowWindow(m_hitHwnd, SW_HIDE);
        }
        m_fullscreenSlideY.target = -(kExpandedH + 40.0f);
    } else {
        m_fullscreenSlideY.target = 0.0f;
        if (m_renderHwnd) {
            ShowWindow(m_renderHwnd, SW_SHOWNOACTIVATE);
            if (!m_screenshotYielded) {
                SetWindowPos(m_renderHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
        }
        if (m_hitHwnd) {
            SyncIslandHitRegion(true);
            ShowWindow(m_hitHwnd, SW_SHOWNOACTIVATE);
        }
    }
    m_dirty = true;
    if (m_ctx) m_ctx->RequestFrame();
}

void IslandWindow::EnsureTopmostOverDesktop() {
    if (!m_renderHwnd || m_fullscreenHidden || m_screenshotYielded) {
        return;
    }
    if (m_ctx && m_ctx->ActiveScreenshotOverlay() != nullptr) {
        return;
    }
    SetWindowPos(m_renderHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    if (m_hitHwnd) {
        SetWindowPos(m_hitHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
}

void IslandWindow::ApplyScreenshotYield(HWND screenshotHwnd) {
    if (!m_renderHwnd || m_fullscreenHidden) {
        return;
    }
    if (screenshotHwnd && IsWindow(screenshotHwnd)) {
        m_screenshotYielded = true;
        SetWindowPos(m_renderHwnd, screenshotHwnd, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        if (m_hitHwnd) {
            SetWindowPos(m_hitHwnd, screenshotHwnd, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
    } else {
        m_screenshotYielded = false;
        SetWindowPos(m_renderHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        if (m_hitHwnd) {
            SetWindowPos(m_hitHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
    }
}

void IslandWindow::OnDeviceLost() {
    ReleaseRenderResources();
}

void IslandWindow::OnDeviceRestored() {
    if (CreateRenderResources()) {
        m_dirty = true;
        if (m_ctx) m_ctx->RequestFrame();
    }
}

void IslandWindow::RefreshPowerStatus() {
    SYSTEM_POWER_STATUS sps{};
    if (GetSystemPowerStatus(&sps) && sps.BatteryFlag != 128 && sps.BatteryFlag != 255 && sps.BatteryLifePercent <= 100) {
        m_hasBattery = true;
        m_batteryPercent = static_cast<int>(sps.BatteryLifePercent);
        m_isCharging = (sps.ACLineStatus == 1) || ((sps.BatteryFlag & 8) != 0);
    } else {
        m_hasBattery = false;
    }
}

void IslandWindow::RefreshCompactClockText() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t tBuf[16]{};
    swprintf_s(tBuf, L"%02u:%02u", st.wHour, st.wMinute);
    m_compactTimeText = tBuf;

    static constexpr const wchar_t* kWeekdays[7] = { L"周日", L"周一", L"周二", L"周三", L"周四", L"周五", L"周六" };
    wchar_t dBuf[32]{};
    swprintf_s(dBuf, L"%u月%u日 %ls", st.wMonth, st.wDay, kWeekdays[st.wDayOfWeek % 7]);
    m_compactDateText = dBuf;
}

void IslandWindow::ScheduleMinuteClockTimer() {
    if (!m_renderHwnd) return;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    const UINT delayMs = std::max<UINT>(200, (60u - st.wSecond) * 1000u - st.wMilliseconds + 40u);
    SetTimer(m_renderHwnd, kTimerMinuteClock, delayMs, nullptr);
}

void IslandWindow::SyncSysPerfTimer() {
    if (!m_renderHwnd) return;
    if (m_state == IslandState::Expanded && m_activeTab == Tab::Overview) {
        SampleSystemPerformance();
        SetTimer(m_renderHwnd, kTimerSysPerf, 1000, nullptr);
    } else {
        KillTimer(m_renderHwnd, kTimerSysPerf);
    }
}

void IslandWindow::SampleSystemPerformance() {
    FILETIME ftIdle{}, ftKernel{}, ftUser{};
    if (GetSystemTimes(&ftIdle, &ftKernel, &ftUser)) {
        auto toU64 = [](const FILETIME& ft) -> ULONGLONG {
            return (static_cast<ULONGLONG>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        };
        const ULONGLONG idle = toU64(ftIdle);
        const ULONGLONG kernel = toU64(ftKernel);
        const ULONGLONG user = toU64(ftUser);
        if (m_prevCpuKernel != 0 || m_prevCpuUser != 0) {
            const ULONGLONG dIdle = idle - m_prevCpuIdle;
            const ULONGLONG dSys = (kernel - m_prevCpuKernel) + (user - m_prevCpuUser);
            if (dSys > 0) {
                const double busy = static_cast<double>(dSys > dIdle ? (dSys - dIdle) : 0) / static_cast<double>(dSys);
                m_cpuPercent = std::clamp(static_cast<float>(busy * 100.0), 0.0f, 100.0f);
            }
        }
        m_prevCpuIdle = idle;
        m_prevCpuKernel = kernel;
        m_prevCpuUser = user;
    }

    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (GlobalMemoryStatusEx(&mem) && mem.ullTotalPhys > 0) {
        constexpr double kGb = 1024.0 * 1024.0 * 1024.0;
        m_ramTotalGb = static_cast<float>(static_cast<double>(mem.ullTotalPhys) / kGb);
        m_ramUsedGb = static_cast<float>(static_cast<double>(mem.ullTotalPhys - mem.ullAvailPhys) / kGb);
        m_ramPercent = std::clamp(static_cast<float>(mem.dwMemoryLoad), 0.0f, 100.0f);
    }
}

void IslandWindow::ShowToast(const std::wstring& msg, UINT durationMs) {
    m_toastText = msg;
    if (m_renderHwnd) {
        SetTimer(m_renderHwnd, kTimerToastClear, durationMs, nullptr);
    }
    UpdateTargetState();
    m_dirty = true;
    if (m_ctx) m_ctx->RequestFrame();
}

void IslandWindow::RegisterMouseRawInput(bool enable) {
    if (!m_renderHwnd) return;
    if (enable && !m_rawInputRegistered) {
        RAWINPUTDEVICE rid{};
        rid.usUsagePage = 0x01;
        rid.usUsage = 0x02;
        rid.dwFlags = RIDEV_INPUTSINK;
        rid.hwndTarget = m_renderHwnd;
        if (RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
            m_rawInputRegistered = true;
        }
    } else if (!enable && m_rawInputRegistered) {
        RAWINPUTDEVICE rid{};
        rid.usUsagePage = 0x01;
        rid.usUsage = 0x02;
        rid.dwFlags = RIDEV_REMOVE;
        rid.hwndTarget = nullptr;
        RegisterRawInputDevices(&rid, 1, sizeof(rid));
        m_rawInputRegistered = false;
    }
}

void IslandWindow::ScheduleNextPetBlink() {
    if (!m_renderHwnd || !m_petEnabled) return;
    static thread_local std::mt19937 rng{ std::random_device{}() };
    std::uniform_int_distribution<UINT> dist(2800, 6500);
    SetTimer(m_renderHwnd, kTimerPetBlink, dist(rng), nullptr);
}

void IslandWindow::MarkCursorActivity() {
    m_lastCursorMoveMs = GetTickCount64();
    m_idleSuspended = false;
    if (m_renderHwnd) {
        SetTimer(m_renderHwnd, kTimerIdleSuspend, kCursorIdleSuspendMs + 50, nullptr);
    }
}

void IslandWindow::UpdatePetGazeFromGlobalCursor() {
    if (!m_petEnabled || !m_renderHwnd || m_fullscreenHidden) {
        return;
    }
    POINT pt{};
    if (!GetCursorPos(&pt)) {
        return;
    }
    const float totalScale = m_dpiScale * EffectiveScale();
    const float petScreenX = static_cast<float>(m_overlayX) + m_petCenterDipX * totalScale;
    const float petScreenY = static_cast<float>(m_overlayY) + m_petCenterDipY * totalScale;
    const float dx = static_cast<float>(pt.x) - petScreenX;
    const float dy = static_cast<float>(pt.y) - petScreenY;
    const float dist = std::sqrt(dx * dx + dy * dy);
    const float reach = std::clamp(dist / (220.0f * m_dpiScale), 0.0f, 1.0f);
    if (dist > 1.0f) {
        m_petLookX.target = (dx / dist) * reach;
        m_petLookY.target = (dy / dist) * reach;
    } else {
        m_petLookX.target = 0.0f;
        m_petLookY.target = 0.0f;
    }

    const float localDipX = (static_cast<float>(pt.x) - static_cast<float>(m_overlayX)) / totalScale;
    const float localDipY = (static_cast<float>(pt.y) - static_cast<float>(m_overlayY)) / totalScale;
    const float pdx = localDipX - m_petCenterDipX;
    const float pdy = localDipY - m_petCenterDipY;
    const float hitR = m_petRadiusDip + 5.0f;
    const bool nowPetHover = m_cursorInsideCapsule && (pdx * pdx + pdy * pdy <= hitR * hitR);
    if (nowPetHover != m_petHovered) {
        m_petHovered = nowPetHover;
        m_petSmile.target = m_petHovered ? 1.0f : 0.0f;
        m_petTilt.target = m_petHovered ? 10.0f : 0.0f;
    }
}

float IslandWindow::MeasureTextWidthDip(const std::wstring& text, IDWriteTextFormat* fmt) const {
    if (!m_ctx || !fmt || text.empty()) return 0.0f;
    IDWriteFactory* dw = m_ctx->Graphics().DWriteFactory();
    if (!dw) return 0.0f;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dw->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), fmt, 2000.0f, 40.0f, &layout))) {
        return 0.0f;
    }
    DWRITE_TEXT_METRICS tm{};
    return SUCCEEDED(layout->GetMetrics(&tm)) ? tm.widthIncludingTrailingWhitespace : 0.0f;
}

void IslandWindow::OnMediaServiceUpdated() {
    UpdateLyricsAndAudioState(0.0f);
    UpdateTargetState();
    m_dirty = true;
    if (m_ctx) m_ctx->RequestFrame();
}

void IslandWindow::UpdateLyricsAndAudioState(float dt) {
    if (!m_ctx) return;
    const auto& media = m_ctx->Media();
    const auto& ms = media.State();

    if (!ms.hasSession) {
        m_lastLyricIndex = -2;
        m_prevLyricLine.clear();
        m_currLyricLine.clear();
        m_nextLyricLine.clear();
        m_outgoingLyricLine.clear();
        m_lyricTransition = 1.0f;
        m_lyricMarqueePhase = 0.0f;
        return;
    }

    const double posSec = media.CurrentPositionSec();
    std::wstring prevL, currL, nextL;
    int currIdx = -1;
    double secToNext = -1.0;
    const bool hasLyr = media.GetLyricWindow(posSec, prevL, currL, nextL, currIdx, secToNext);

    std::wstring displayLine = hasLyr ? currL : (ms.title + (ms.artist.empty() ? L"" : (L" · " + ms.artist)));
    if (displayLine != m_currLyricLine || currIdx != m_lastLyricIndex) {
        if (!m_currLyricLine.empty() && displayLine != m_currLyricLine) {
            m_outgoingLyricLine = m_currLyricLine;
            m_lyricTransition = 0.0f;
        }
        m_prevLyricLine = std::move(prevL);
        m_currLyricLine = std::move(displayLine);
        m_nextLyricLine = std::move(nextL);
        m_lastLyricIndex = currIdx;
        m_lyricMarqueePhase = 0.0f;

        const float textW = MeasureTextWidthDip(m_currLyricLine, m_lyricBarFmt.Get());
        const float petPad = m_petEnabled ? 24.0f : 0.0f;
        const float desired = 14.0f + 22.0f + 8.0f + petPad + textW + 14.0f + 22.0f + 14.0f;
        m_musicBarDesiredW = std::clamp(desired, kMusicBarMinW, kMusicBarMaxW);
        if (m_state == IslandState::MusicBar) {
            m_width.target = m_musicBarDesiredW;
        }
    }

    if (m_lyricTransition < 1.0f && dt > 0.0f) {
        m_lyricTransition = std::min(1.0f, m_lyricTransition + dt / kLyricTransitionSec);
        if (m_lyricTransition >= 1.0f) {
            m_outgoingLyricLine.clear();
        }
    }

    if (ms.isPlaying && dt > 0.0f) {
        m_lyricMarqueePhase += dt;
        m_vizTime += dt;
        m_petMusicBouncePhase += dt * 4.8f;
        if (m_petMusicBouncePhase > 2.0f * kPi) m_petMusicBouncePhase -= 2.0f * kPi;

        static constexpr float kFreq[4] = { 5.2f, 7.6f, 6.1f, 8.4f };
        static constexpr float kPhase[4] = { 0.0f, 1.3f, 2.7f, 4.1f };
        for (int i = 0; i < 4; ++i) {
            const float wave = 0.5f + 0.35f * std::sin(m_vizTime * kFreq[i] + kPhase[i])
                             + 0.15f * std::sin(m_vizTime * (kFreq[i] * 1.73f) + kPhase[i] * 0.7f);
            m_vizBars[i] = std::clamp(wave, 0.18f, 1.0f);
        }
    } else if (dt > 0.0f) {
        for (int i = 0; i < 4; ++i) {
            m_vizBars[i] += (0.20f - m_vizBars[i]) * std::min(1.0f, dt * 10.0f);
        }
    }
}

void IslandWindow::UpdateTargetState() {
    if (!m_ctx) return;
    const auto& cfg = m_ctx->ConfigMgr().Config();
    const auto& ms = m_ctx->Media().State();
    const bool showClock = (cfg.islandShowClock != 0);
    const bool showBattery = (cfg.islandShowBattery != 0) && m_hasBattery;
    const bool showLyric = (cfg.islandShowLyric != 0);
    const bool musicBarActive = ms.hasSession && ms.isPlaying && showLyric && m_toastText.empty();

    const IslandState prevState = m_state;
    if (m_state != IslandState::Expanded) {
        m_state = musicBarActive ? IslandState::MusicBar : IslandState::Compact;
    }

    if (m_state == IslandState::Expanded) {
        m_isExpandingMotion = true;
        m_width.target = kExpandedW;
        m_height.target = kExpandedH;
        m_radius.target = kExpandedRadius;
    } else if (m_state == IslandState::MusicBar) {
        m_isExpandingMotion = (prevState == IslandState::Compact);
        m_width.target = std::clamp(m_musicBarDesiredW, kMusicBarMinW, kMusicBarMaxW);
        m_height.target = kMusicBarH;
        m_radius.target = kMusicBarH * 0.5f;
    } else {
        m_isExpandingMotion = false;
        float w = kCompactMinW;
        if (!m_toastText.empty()) {
            const float tw = MeasureTextWidthDip(m_toastText, m_compactTextFmt.Get());
            w = std::clamp(tw + 52.0f, 180.0f, 320.0f);
        } else {
            const int slots = (showClock ? 1 : 0) + (showBattery ? 1 : 0);
            if (slots == 1) w = 184.0f;
            else if (slots >= 2) w = 216.0f;
            w = std::clamp(w, kCompactMinW, kCompactMaxW);
        }
        m_width.target = w;
        m_height.target = kCompactH;
        m_radius.target = kCompactH * 0.5f;
    }

    m_compactAlpha.target = (m_state == IslandState::Compact) ? 1.0f : 0.0f;
    m_musicBarAlpha.target = (m_state == IslandState::MusicBar) ? 1.0f : 0.0f;
    m_expandedAlpha.target = (m_state == IslandState::Expanded) ? 1.0f : 0.0f;
    SyncIslandHitRegion(false);
}

void IslandWindow::EnterExpandedState(bool /*autoSelectMusicTab*/) {
    if (m_fullscreenHidden || m_state == IslandState::Expanded) {
        return;
    }
    if (m_ctx) {
        m_ctx->NotifyTransientPopupOpened(this);
    }
    m_state = IslandState::Expanded;
    m_isExpandingMotion = true;
    m_expandOutsideSinceMs = 0;
    m_tabPillX.Snap(TabRect(D2D1::RectF(0, 0, kExpandedW, kExpandedH), static_cast<int>(m_activeTab)).left);
    SyncSysPerfTimer();
    UpdateTargetState();
    SyncIslandHitRegion(true);
    if (m_renderHwnd) {
        SetTimer(m_renderHwnd, kTimerExpandGuard, 80, nullptr);
    }
    m_dirty = true;
    if (m_ctx) m_ctx->RequestFrame();
}

void IslandWindow::RequestCollapseState() {
    if (m_state != IslandState::Expanded || m_pinned) {
        return;
    }
    if (m_renderHwnd) {
        KillTimer(m_renderHwnd, kTimerExpandGuard);
        KillTimer(m_renderHwnd, kTimerHoverOutGrace);
    }
    m_expandOutsideSinceMs = 0;
    m_hoverOutGraceArmed = false;
    m_cursorInsideCapsule = false;
    m_state = IslandState::Compact;
    m_isExpandingMotion = false;
    m_hoveredTab = -1;
    m_hoveredButton = -1;
    m_pressedButton = -1;
    m_seekHovered = false;
    m_seekThickness.target = 5.0f;
    for (int i = 0; i < 3; ++i) m_btnScale[i].target = 1.0f;
    SyncSysPerfTimer();
    UpdateTargetState();
    SyncIslandHitRegion(true);
    ClickAuditLog::Instance().AuditVisibleClickableWindows("IslandCollapse");
    AuditIslandPassThrough("IslandCollapse");
    m_dirty = true;
    if (m_ctx) m_ctx->RequestFrame();
}

void IslandWindow::SwitchTab(Tab newTab) {
    if (m_activeTab == newTab) {
        return;
    }
    m_activeTab = newTab;
    m_tabPillX.target = TabRect(D2D1::RectF(0, 0, kExpandedW, kExpandedH), static_cast<int>(m_activeTab)).left;
    if (m_activeTab == Tab::AiQuota && m_ctx) {
        m_ctx->Quota().RefreshIfStale(60);
    }
    SyncSysPerfTimer();
    m_dirty = true;
    if (m_ctx) m_ctx->RequestFrame();
}

bool IslandWindow::StepAndRender(float dt) {
    if (!m_renderHwnd || !m_ctx || !m_d2dContext || !m_swapChain) {
        return false;
    }

    const float clampedDt = std::clamp(dt, 0.0f, 0.05f);
    const auto& cfg = m_ctx->ConfigMgr().Config();
    if (cfg.islandShowClock != m_lastShowClock ||
        cfg.islandShowBattery != m_lastShowBattery ||
        cfg.islandShowLyric != m_lastShowLyric) {
        m_lastShowClock = cfg.islandShowClock;
        m_lastShowBattery = cfg.islandShowBattery;
        m_lastShowLyric = cfg.islandShowLyric;
        UpdateTargetState();
        m_dirty = true;
    }

    const auto& ms = m_ctx->Media().State();
    const bool musicPlaying = ms.hasSession && ms.isPlaying;

    const bool altNow = IsAltPassThroughActive();
    if (altNow != m_altPassThrough) {
        m_altPassThrough = altNow;
        m_altAlpha.target = altNow ? 0.30f : 1.0f;
        SetHitWindowPassThrough(altNow);
        m_dirty = true;
        if (altNow) SetTimer(m_renderHwnd, kTimerAltPoll, 32, nullptr);
        else KillTimer(m_renderHwnd, kTimerAltPoll);
    }

    UpdateLyricsAndAudioState(clampedDt);

    bool blinkAnimating = false;
    if (m_petBlinking) {
        m_petBlinkElapsed += clampedDt;
        const float totalBlink = kBlinkCloseSec + kBlinkOpenSec;
        if (m_petBlinkElapsed < kBlinkCloseSec) {
            m_petBlinkClosure = EaseOutCubic(m_petBlinkElapsed / kBlinkCloseSec);
            blinkAnimating = true;
        } else if (m_petBlinkElapsed < totalBlink) {
            m_petBlinkClosure = 1.0f - EaseInOutCubic((m_petBlinkElapsed - kBlinkCloseSec) / kBlinkOpenSec);
            blinkAnimating = true;
        } else {
            m_petBlinking = false;
            m_petBlinkElapsed = 0.0f;
            m_petBlinkClosure = 0.0f;
            if (m_petDoubleBlinkPending) {
                m_petDoubleBlinkPending = false;
                SetTimer(m_renderHwnd, kTimerDoubleBlink, 120, nullptr);
            } else {
                ScheduleNextPetBlink();
            }
        }
    }

    const float morphK = m_isExpandingMotion ? kExpandStiffness : kCollapseStiffness;
    const float morphC = m_isExpandingMotion ? kExpandDamping : kCollapseDamping;

    const float baseH = (m_state == IslandState::MusicBar) ? kMusicBarH : kCompactH;
    const float expandNorm = std::clamp((m_height.value - baseH) / std::max(1.0f, kExpandedH - baseH), 0.0f, 1.0f);

    if (m_state == IslandState::Expanded) {
        m_compactAlpha.target = 0.0f;
        m_musicBarAlpha.target = 0.0f;
        m_expandedAlpha.target = (expandNorm >= 0.40f) ? 1.0f : 0.0f;
    } else {
        m_expandedAlpha.target = 0.0f;
        const bool readyCompact = (expandNorm <= 0.42f);
        m_compactAlpha.target = (readyCompact && m_state == IslandState::Compact) ? 1.0f : 0.0f;
        m_musicBarAlpha.target = (readyCompact && m_state == IslandState::MusicBar) ? 1.0f : 0.0f;
    }

    m_physicsAccum = std::min(m_physicsAccum + clampedDt, 0.05f);
    bool anyMoving = false;
    while (m_physicsAccum >= kSubstepSec) {
        anyMoving |= StepSpring240(m_width, kSubstepSec, morphK, morphC, 0.05f, 0.08f);
        anyMoving |= StepSpring240(m_height, kSubstepSec, morphK, morphC, 0.05f, 0.08f);
        anyMoving |= StepSpring240(m_radius, kSubstepSec, morphK, morphC, 0.05f, 0.08f);
        anyMoving |= StepSpring240(m_fullscreenSlideY, kSubstepSec, 220.0f, 28.0f, 0.05f, 0.08f);
        anyMoving |= StepSpring240(m_altAlpha, kSubstepSec, 340.0f, 32.0f, 0.004f, 0.01f);

        anyMoving |= StepSpring240(m_compactAlpha, kSubstepSec, 460.0f, 38.0f, 0.004f, 0.01f);
        anyMoving |= StepSpring240(m_musicBarAlpha, kSubstepSec, 460.0f, 38.0f, 0.004f, 0.01f);
        anyMoving |= StepSpring240(m_expandedAlpha, kSubstepSec, 420.0f, 36.0f, 0.004f, 0.01f);
        anyMoving |= StepSpring240(m_tabPillX, kSubstepSec, 420.0f, 34.0f, 0.05f, 0.08f);

        anyMoving |= StepSpring240(m_seekThickness, kSubstepSec, 360.0f, 30.0f, 0.02f, 0.05f);
        for (int i = 0; i < 3; ++i) {
            anyMoving |= StepSpring240(m_btnScale[i], kSubstepSec, 480.0f, 32.0f, 0.003f, 0.01f);
        }

        if (m_petEnabled) {
            anyMoving |= StepSpring240(m_petLookX, kSubstepSec, 130.0f, 20.0f, 0.004f, 0.01f);
            anyMoving |= StepSpring240(m_petLookY, kSubstepSec, 130.0f, 20.0f, 0.004f, 0.01f);
            anyMoving |= StepSpring240(m_petTilt, kSubstepSec, 240.0f, 24.0f, 0.02f, 0.05f);
            anyMoving |= StepSpring240(m_petSmile, kSubstepSec, 300.0f, 28.0f, 0.004f, 0.01f);
        }
        m_physicsAccum -= kSubstepSec;
    }

    // 驱动顶部 Tab 栏液态玻璃折射小球/胶囊弹簧物理（stiffness=360, damping=24 + 水平速度拉伸）
    std::optional<LensTarget> tabLensTarget;
    if (m_state == IslandState::Expanded) {
        constexpr float kStripLeft = 8.0f;
        constexpr float kStripTop = 4.0f;
        const float totalScale = m_dpiScale * EffectiveScale();
        const int targetIdx = (m_hoveredTab >= 0 && m_hoveredTab < kTabCount)
            ? m_hoveredTab : static_cast<int>(m_activeTab);
        const D2D1_RECT_F tr = TabRect(D2D1::RectF(0.0f, 0.0f, kExpandedW, kExpandedH), targetIdx);
        LensTarget lt{};
        lt.centerX = ((tr.left + tr.right) * 0.5f - kStripLeft) * totalScale;
        lt.centerY = ((tr.top + tr.bottom) * 0.5f - kStripTop) * totalScale;
        lt.width = ((tr.right - tr.left) + 4.0f) * totalScale;
        lt.height = ((tr.bottom - tr.top) + 4.0f) * totalScale;
        lt.cornerRadius = lt.height * 0.5f;
        tabLensTarget = lt;
    }
    const bool tabLensMoving = m_tabLensEffect.UpdatePhysics(clampedDt, tabLensTarget);
    anyMoving |= tabLensMoving;

    // 动画过程中不再每帧高频调用 SetWindowPos + SetWindowRgn；仅在动画刚收敛静止时做一次最终目标校验
    if (m_wasAnimating && !anyMoving) {
        SyncIslandHitRegion(false);
    }
    m_wasAnimating = anyMoving;

    if (m_fullscreenHidden && IsSpringSettled(m_fullscreenSlideY, 0.1f, 0.1f)) {
        if (IsWindowVisible(m_renderHwnd)) ShowWindow(m_renderHwnd, SW_HIDE);
        if (m_hitHwnd && IsWindowVisible(m_hitHwnd)) ShowWindow(m_hitHwnd, SW_HIDE);
        m_dirty = false;
        return false;
    }

    const ULONGLONG nowMs = GetTickCount64();
    const bool lyricAnimating = (m_lyricTransition < 1.0f);
    const bool hasAnyAnimation = anyMoving || blinkAnimating || lyricAnimating;
    // 灵动岛音乐条仅迷你波形在动时节流至 ~30fps（33ms），避免无形变时 250Hz 空跑重绘
    static ULONGLONG s_lastWaveDrawMs = 0;
    bool waveTickDue = false;
    if (musicPlaying && !hasAnyAnimation && !m_dirty) {
        if (nowMs - s_lastWaveDrawMs >= 33) {
            s_lastWaveDrawMs = nowMs;
            waveTickDue = true;
        }
    }
    const bool shouldDraw = m_dirty || hasAnyAnimation || waveTickDue;
    if (shouldDraw) {
        if (musicPlaying) {
            s_lastWaveDrawMs = nowMs;
        }
        RenderFrame();
        m_dirty = false;
    }

    const bool cursorRecentlyActive = (nowMs - m_lastCursorMoveMs) < kCursorIdleSuspendMs;

    // 严禁在静态音乐播放态持续返回 true 驱动 240Hz VSync 空转！仅在真实动画进行中才续帧，静止立即回落 idle_wait (0% CPU)
    if (!hasAnyAnimation && !cursorRecentlyActive) {
        m_idleSuspended = true;
        return false;
    }
    return hasAnyAnimation;
}

void IslandWindow::RenderFrame() {
    if (!m_ctx || !m_d2dContext || !m_swapChain || !m_targetBitmap) {
        return;
    }

    const D2D1_RECT_F capRect = CurrentCapsuleRectDip();
    const float capRadius = CurrentCapsuleRadiusDip();
    const float globalAlpha = std::clamp(m_altAlpha.value, 0.0f, 1.0f);
    const float totalScale = m_dpiScale * EffectiveScale();

    // 若需要绘制展开大卡，先渲染顶部 Tab 液态玻璃折射层，再将展开大卡绘制到常驻离屏缓存
    const float expA = std::clamp(m_expandedAlpha.value, 0.0f, 1.0f) * globalAlpha;
    bool hasExpandedCache = false;
    if (expA > 0.005f) {
        RenderTabStripWithLens(totalScale);
        const UINT cardPxW = std::max(1u, static_cast<UINT>(std::lround(kExpandedW * totalScale)));
        const UINT cardPxH = std::max(1u, static_cast<UINT>(std::lround(kExpandedH * totalScale)));
        if (EnsureExpandedCache(cardPxW, cardPxH)) {
            m_d2dContext->SetTarget(m_expandedCacheD2dBmp.Get());
            m_d2dContext->BeginDraw();
            m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
            m_d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
            DrawExpandedCard(m_d2dContext.Get(), D2D1::RectF(0.0f, 0.0f, kExpandedW, kExpandedH), 1.0f);
            if (SUCCEEDED(m_d2dContext->EndDraw())) {
                hasExpandedCache = true;
            }
        }
    }

    m_d2dContext->SetTarget(m_targetBitmap.Get());
    m_d2dContext->BeginDraw();
    m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
    m_d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    // 1. iOS 原生黑曜石灵动岛机身
    DrawIosObsidianShell(m_d2dContext.Get(), capRect, capRadius, globalAlpha);

    // 2. 圆角裁切内错峰合成三态内容
    Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> clipGeo;
    Microsoft::WRL::ComPtr<ID2D1Layer> clipLayer;
    bool clipOn = false;
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(capRect, capRadius, capRadius);
    if (SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreateRoundedRectangleGeometry(rr, &clipGeo)) &&
        SUCCEEDED(m_d2dContext->CreateLayer(&clipLayer))) {
        m_d2dContext->PushLayer(D2D1::LayerParameters1(capRect, clipGeo.Get()), clipLayer.Get());
        clipOn = true;
    }

    const float cmpA = std::clamp(m_compactAlpha.value, 0.0f, 1.0f) * globalAlpha;
    if (cmpA > 0.005f) {
        const float sc = 0.95f + 0.05f * std::clamp(m_compactAlpha.value, 0.0f, 1.0f);
        DrawCompactContent(m_d2dContext.Get(), capRect, cmpA, sc);
    }

    const float barA = std::clamp(m_musicBarAlpha.value, 0.0f, 1.0f) * globalAlpha;
    if (barA > 0.005f) {
        const float sc = 0.95f + 0.05f * std::clamp(m_musicBarAlpha.value, 0.0f, 1.0f);
        DrawMusicBarContent(m_d2dContext.Get(), capRect, barA, sc);
    }

    if (expA > 0.005f) {
        const float sc = 0.95f + 0.05f * std::clamp(m_expandedAlpha.value, 0.0f, 1.0f);
        const float cx = (capRect.left + capRect.right) * 0.5f;
        const float cy = (capRect.top + capRect.bottom) * 0.5f;
        const D2D1_RECT_F cardDest = D2D1::RectF(
            cx - kExpandedW * 0.5f, cy - kExpandedH * 0.5f,
            cx + kExpandedW * 0.5f, cy + kExpandedH * 0.5f);
        m_d2dContext->SetTransform(D2D1::Matrix3x2F::Scale(sc, sc, D2D1::Point2F(cx, cy)));
        if (hasExpandedCache && m_expandedCacheD2dBmp) {
            m_d2dContext->DrawBitmap(m_expandedCacheD2dBmp.Get(), cardDest, expA, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        } else {
            DrawExpandedCard(m_d2dContext.Get(), cardDest, expA);
        }
        m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
    }

    if (clipOn) {
        m_d2dContext->PopLayer();
    }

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

void IslandWindow::DrawIosObsidianShell(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float radius, float alpha) {
    if (!dc || !m_ctx || alpha <= 0.004f) {
        return;
    }
    using Microsoft::WRL::ComPtr;
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rect, radius, radius);

    // 1. 柔和多层苹果硬件级悬浮扩散阴影（浅色壁纸上立体深邃）
    for (int i = 0; i < 4; ++i) {
        const float spread = 1.0f + static_cast<float>(i) * 1.6f;
        const float op = (0.14f - static_cast<float>(i) * 0.03f) * alpha;
        if (op <= 0.0f) continue;
        ComPtr<ID2D1SolidColorBrush> sh;
        if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, op), &sh))) {
            const D2D1_RECT_F sr = D2D1::RectF(
                rect.left - spread,
                rect.top - spread * 0.2f + 3.2f,
                rect.right + spread,
                rect.bottom + spread + 3.2f);
            dc->DrawRoundedRectangle(D2D1::RoundedRect(sr, radius + spread, radius + spread), sh.Get(), 3.2f);
        }
    }

    // 2. 纯正 visionOS / iOS OLED 黑曜石机身（#060608）
    {
        ComPtr<ID2D1SolidColorBrush> obsidianBr;
        if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(0.024f, 0.024f, 0.031f, 0.985f * alpha), &obsidianBr))) {
            dc->FillRoundedRectangle(rr, obsidianBr.Get());
        }
    }

    // 3. 顶部极微妙径向环境光（rgba(255,255,255,0.035)），杜绝右侧接缝与溢白
    {
        D2D1_GRADIENT_STOP topStops[2]{
            { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.035f * alpha) },
            { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f) }
        };
        ComPtr<ID2D1GradientStopCollection> col;
        ComPtr<ID2D1RadialGradientBrush> br;
        const float cx = (rect.left + rect.right) * 0.5f;
        const float rw = (rect.right - rect.left) * 0.55f;
        const float rh = std::max(28.0f, (rect.bottom - rect.top) * 0.45f);
        if (SUCCEEDED(dc->CreateGradientStopCollection(topStops, 2, &col)) &&
            SUCCEEDED(dc->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(D2D1::Point2F(cx, rect.top), D2D1::Point2F(0, 0), rw, rh),
                col.Get(), &br))) {
            dc->FillRoundedRectangle(rr, br.Get());
        }
    }

    const auto& ms = m_ctx->Media().State();
    const float musicGlow = (m_state == IslandState::MusicBar || (m_state == IslandState::Expanded && m_activeTab == Tab::Music))
        ? std::max(m_musicBarAlpha.value, m_expandedAlpha.value) : 0.0f;
    if (ms.hasSession && ms.hasCoverAccent && musicGlow > 0.01f) {
        const D2D1_COLOR_F ac = ms.coverAccent;
        D2D1_GRADIENT_STOP stops[2]{
            { 0.0f, D2D1::ColorF(ac.r, ac.g, ac.b, 0.18f * musicGlow * alpha) },
            { 1.0f, D2D1::ColorF(ac.r, ac.g, ac.b, 0.0f) }
        };
        ComPtr<ID2D1GradientStopCollection> col;
        ComPtr<ID2D1RadialGradientBrush> radBr;
        if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 2, &col)) &&
            SUCCEEDED(dc->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(
                    D2D1::Point2F(rect.left + 58.0f, rect.top + std::min(72.0f, (rect.bottom - rect.top) * 0.5f)),
                    D2D1::Point2F(0.0f, 0.0f), 110.0f, 82.0f),
                col.Get(), &radBr))) {
            dc->FillRoundedRectangle(rr, radBr.Get());
        }
    }

    // 4. 0.75px 顶部高光渐变描边（顶部 0.16 -> 底部 0.03），内缩 0.5px 严密对齐圆角
    D2D1_GRADIENT_STOP rimStops[2]{
        { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f * alpha) },
        { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.03f * alpha) }
    };
    ComPtr<ID2D1GradientStopCollection> rimCol;
    ComPtr<ID2D1LinearGradientBrush> rimBr;
    if (SUCCEEDED(dc->CreateGradientStopCollection(rimStops, 2, &rimCol)) &&
        SUCCEEDED(dc->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(D2D1::Point2F(rect.left, rect.top),
                                                D2D1::Point2F(rect.left, rect.bottom)),
            rimCol.Get(), &rimBr))) {
        dc->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(rect.left + 0.5f, rect.top + 0.5f, rect.right - 0.5f, rect.bottom - 0.5f),
                              std::max(radius - 0.5f, 1.0f), std::max(radius - 0.5f, 1.0f)),
            rimBr.Get(), 0.75f);
    }
}

void IslandWindow::DrawCompanionPet(ID2D1DeviceContext* dc, float cx, float cy, float radius, float alpha) {
    if (!dc || !m_petEnabled || alpha <= 0.005f) return;
    using Microsoft::WRL::ComPtr;

    m_petCenterDipX = cx;
    m_petCenterDipY = cy;
    m_petRadiusDip = radius;

    const bool playing = m_ctx && m_ctx->Media().State().hasSession && m_ctx->Media().State().isPlaying;
    const float bounceY = playing ? (-std::fabs(std::sin(m_petMusicBouncePhase)) * 1.15f) : 0.0f;
    const float scaleX = playing ? (1.0f + std::sin(m_petMusicBouncePhase * 2.0f) * 0.022f) : 1.0f;
    const float scaleY = playing ? (1.0f - std::sin(m_petMusicBouncePhase * 2.0f) * 0.022f) : 1.0f;

    D2D1::Matrix3x2F prevXf;
    dc->GetTransform(&prevXf);
    const float drawCy = cy + bounceY;
    dc->SetTransform(
        D2D1::Matrix3x2F::Scale(scaleX, scaleY, D2D1::Point2F(cx, drawCy)) *
        D2D1::Matrix3x2F::Rotation(m_petTilt.value, D2D1::Point2F(cx, drawCy)) *
        prevXf);

    // 融入 OLED 黑底的暗透玻璃灵动光球（带冰蓝微内辉光与顶部玻璃高光，摒弃生硬白贴纸球底）
    D2D1_GRADIENT_STOP stops[3]{
        { 0.0f, D2D1::ColorF(0.24f, 0.34f, 0.52f, 0.92f * alpha) },
        { 0.58f, D2D1::ColorF(0.10f, 0.14f, 0.22f, 0.96f * alpha) },
        { 1.0f, D2D1::ColorF(0.05f, 0.07f, 0.12f, 0.98f * alpha) }
    };
    ComPtr<ID2D1GradientStopCollection> col;
    ComPtr<ID2D1RadialGradientBrush> bodyBr;
    if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 3, &col)) &&
        SUCCEEDED(dc->CreateRadialGradientBrush(
            D2D1::RadialGradientBrushProperties(
                D2D1::Point2F(cx - radius * 0.22f, drawCy - radius * 0.28f),
                D2D1::Point2F(0.0f, 0.0f), radius * 1.25f, radius * 1.25f),
            col.Get(), &bodyBr))) {
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, drawCy), radius, radius * 0.95f), bodyBr.Get());
    }
    ComPtr<ID2D1SolidColorBrush> orbRim;
    if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(0.62f, 0.84f, 1.0f, 0.34f * alpha), &orbRim))) {
        dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, drawCy), radius - 0.4f, radius * 0.95f - 0.4f), orbRim.Get(), 0.85f);
    }

    const float faceShiftX = std::clamp(m_petLookX.value, -1.0f, 1.0f) * 1.5f;
    const float faceShiftY = std::clamp(m_petLookY.value, -1.0f, 1.0f) * 1.5f;
    const float eyeOffsetX = radius * 0.34f;
    const float eyeBaseY = drawCy - radius * 0.05f + faceShiftY;
    const float eyeRx = radius * 0.21f;
    const float eyeRy = radius * 0.27f;
    const float smile = std::clamp(m_petSmile.value, 0.0f, 1.0f);

    if (smile > 0.02f) {
        ComPtr<ID2D1SolidColorBrush> blushBr;
        if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.56f, 0.68f, 0.48f * smile * alpha), &blushBr))) {
            const float bx = radius * 0.52f;
            const float by = drawCy + radius * 0.24f + faceShiftY * 0.6f;
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - bx + faceShiftX, by), radius * 0.18f, radius * 0.11f), blushBr.Get());
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + bx + faceShiftX, by), radius * 0.18f, radius * 0.11f), blushBr.Get());
        }
    }

    ComPtr<ID2D1SolidColorBrush> whiteBr, darkBr, glintBr;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f * alpha), &whiteBr);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.08f, 0.10f, 0.16f, 0.98f * alpha), &darkBr);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.90f * alpha), &glintBr);

    if (smile > 0.55f && darkBr) {
        for (int side = -1; side <= 1; side += 2) {
            const float ex = cx + side * eyeOffsetX + faceShiftX;
            const float ey = eyeBaseY + radius * 0.04f;
            ComPtr<ID2D1PathGeometry> arc;
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreatePathGeometry(&arc)) &&
                SUCCEEDED(arc->Open(&sink))) {
                sink->BeginFigure(D2D1::Point2F(ex - eyeRx * 1.05f, ey + eyeRy * 0.25f), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(
                    D2D1::Point2F(ex, ey - eyeRy * 0.85f),
                    D2D1::Point2F(ex + eyeRx * 1.05f, ey + eyeRy * 0.25f)));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                dc->DrawGeometry(arc.Get(), whiteBr.Get(), std::max(1.25f, radius * 0.16f));
            }
        }
    } else if (whiteBr && darkBr && glintBr) {
        const float openFactor = std::max(0.08f, 1.0f - m_petBlinkClosure);
        const float curEyeRy = eyeRy * openFactor;
        const float pupilR = radius * 0.135f;
        const float maxPupilDx = std::max(0.0f, eyeRx - pupilR * 0.85f);
        const float maxPupilDy = std::max(0.0f, curEyeRy - pupilR * 0.85f);

        float pxOff = m_petLookX.value * maxPupilDx;
        float pyOff = m_petLookY.value * maxPupilDy;
        if (maxPupilDx > 0.01f && maxPupilDy > 0.01f) {
            const float norm = (pxOff * pxOff) / (maxPupilDx * maxPupilDx) + (pyOff * pyOff) / (maxPupilDy * maxPupilDy);
            if (norm > 1.0f) {
                const float inv = 1.0f / std::sqrt(norm);
                pxOff *= inv;
                pyOff *= inv;
            }
        }
        for (int side = -1; side <= 1; side += 2) {
            const float ex = cx + side * eyeOffsetX + faceShiftX;
            const float ey = eyeBaseY;
            if (openFactor <= 0.16f) {
                dc->DrawLine(D2D1::Point2F(ex - eyeRx, ey), D2D1::Point2F(ex + eyeRx, ey),
                             whiteBr.Get(), std::max(1.1f, radius * 0.14f));
            } else {
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ex, ey), eyeRx, curEyeRy), whiteBr.Get());
                const float px = ex + pxOff;
                const float py = ey + pyOff;
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px, py), pupilR, std::min(pupilR, curEyeRy * 0.92f)), darkBr.Get());
                const float gr = pupilR * 0.36f;
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px - pupilR * 0.28f, py - pupilR * 0.28f), gr, gr), glintBr.Get());
            }
        }
    }

    if (darkBr) {
        ComPtr<ID2D1PathGeometry> mouth;
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreatePathGeometry(&mouth)) &&
            SUCCEEDED(mouth->Open(&sink))) {
            const float mx = cx + faceShiftX;
            const float my = drawCy + radius * 0.30f + faceShiftY * 0.7f;
            const float mw = radius * (0.16f + 0.08f * smile);
            const float mh = radius * (0.10f + 0.12f * smile);
            sink->BeginFigure(D2D1::Point2F(mx - mw, my), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(mx, my + mh), D2D1::Point2F(mx + mw, my)));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->Close();
            dc->DrawGeometry(mouth.Get(), darkBr.Get(), std::max(1.0f, radius * 0.11f));
        }
    }
    dc->SetTransform(prevXf);
}

void IslandWindow::DrawBatteryBadge(ID2D1DeviceContext* dc, float rightX, float centerY, float alpha) {
    if (!dc || !m_hasBattery || alpha <= 0.005f) return;
    using Microsoft::WRL::ComPtr;

    const float batW = 20.0f;
    const float batH = 10.5f;
    const float tipW = 1.8f;
    const float batLeft = rightX - batW - tipW - 1.5f;
    const float batTop = centerY - batH * 0.5f;

    ComPtr<ID2D1SolidColorBrush> borderBr, fillBr;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.45f * alpha), &borderBr);

    D2D1_COLOR_F fillCol = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.94f * alpha);
    if (m_isCharging) fillCol = D2D1::ColorF(kIosGreen.r, kIosGreen.g, kIosGreen.b, alpha);
    else if (m_batteryPercent <= 20) fillCol = D2D1::ColorF(kIosRed.r, kIosRed.g, kIosRed.b, alpha);
    dc->CreateSolidColorBrush(fillCol, &fillBr);

    if (borderBr) {
        dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(batLeft, batTop, batLeft + batW, batTop + batH), 3.0f, 3.0f), borderBr.Get(), 1.0f);
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(batLeft + batW + 1.0f, centerY - 2.2f, batLeft + batW + 1.0f + tipW, centerY + 2.2f), 0.9f, 0.9f), borderBr.Get());
    }
    if (fillBr) {
        const float innerMaxW = batW - 3.8f;
        const float pct = std::clamp(static_cast<float>(m_batteryPercent) / 100.0f, 0.0f, 1.0f);
        const float fillW = std::max(1.8f, innerMaxW * pct);
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(batLeft + 1.9f, batTop + 1.9f, batLeft + 1.9f + fillW, batTop + batH - 1.9f), 1.6f, 1.6f), fillBr.Get());
    }
    if (m_compactTextFmt) {
        wchar_t pctBuf[8]{};
        swprintf_s(pctBuf, L"%d%%", m_batteryPercent);
        ComPtr<ID2D1SolidColorBrush> txtBr;
        const D2D1_COLOR_F tc = m_isCharging
            ? D2D1::ColorF(kIosGreen.r, kIosGreen.g, kIosGreen.b, 0.96f * alpha)
            : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.88f * alpha);
        if (SUCCEEDED(dc->CreateSolidColorBrush(tc, &txtBr))) {
            m_compactTextFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            dc->DrawTextW(pctBuf, static_cast<UINT32>(wcslen(pctBuf)), m_compactTextFmt.Get(),
                          D2D1::RectF(batLeft - 38.0f, centerY - 9.0f, batLeft - 4.0f, centerY + 9.0f), txtBr.Get());
            m_compactTextFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
    }
}

void IslandWindow::DrawAudioVisualizer(ID2D1DeviceContext* dc, float x, float cy, float maxH, float alpha, D2D1_COLOR_F accent) {
    if (!dc || alpha <= 0.005f) return;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br;
    const D2D1_COLOR_F col = D2D1::ColorF(
        std::clamp(accent.r * 0.78f + 0.22f, 0.0f, 1.0f),
        std::clamp(accent.g * 0.78f + 0.22f, 0.0f, 1.0f),
        std::clamp(accent.b * 0.78f + 0.22f, 0.0f, 1.0f),
        0.96f * alpha);
    if (FAILED(dc->CreateSolidColorBrush(col, &br))) return;

    constexpr float kBarW = 2.5f;
    constexpr float kBarGap = 2.2f;
    for (int i = 0; i < 4; ++i) {
        const float h = std::max(3.2f, maxH * m_vizBars[i]);
        const float bx = x + static_cast<float>(i) * (kBarW + kBarGap);
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx, cy - h * 0.5f, bx + kBarW, cy + h * 0.5f), kBarW * 0.5f, kBarW * 0.5f), br.Get());
    }
}

void IslandWindow::DrawScrollingLyricSingleLine(
    ID2D1DeviceContext* dc,
    const D2D1_RECT_F& box,
    const std::wstring& text,
    float alpha,
    float offsetY,
    float scrollOffsetPx)
{
    if (!dc || !m_lyricBarFmt || text.empty() || alpha <= 0.005f) return;
    using Microsoft::WRL::ComPtr;

    const float boxW = std::max(1.0f, box.right - box.left);
    const float textW = MeasureTextWidthDip(text, m_lyricBarFmt.Get());
    ComPtr<ID2D1SolidColorBrush> txtBr;
    if (FAILED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.94f * alpha), &txtBr))) return;

    ComPtr<ID2D1Layer> maskLayer;
    ComPtr<ID2D1LinearGradientBrush> maskBr;
    bool useFadeMask = (textW > boxW + 2.0f);
    if (useFadeMask && SUCCEEDED(dc->CreateLayer(&maskLayer))) {
        const float fadeFrac = std::clamp(14.0f / boxW, 0.04f, 0.16f);
        D2D1_GRADIENT_STOP stops[4]{
            { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f) },
            { fadeFrac, D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f) },
            { 1.0f - fadeFrac, D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f) },
            { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f) }
        };
        ComPtr<ID2D1GradientStopCollection> col;
        if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 4, &col)) &&
            SUCCEEDED(dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(box.left, box.top), D2D1::Point2F(box.right, box.top)),
                col.Get(), &maskBr))) {
            dc->PushLayer(D2D1::LayerParameters1(box, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                 D2D1::IdentityMatrix(), 1.0f, maskBr.Get()),
                          maskLayer.Get());
        } else {
            useFadeMask = false;
        }
    } else {
        useFadeMask = false;
    }
    if (!useFadeMask) dc->PushAxisAlignedClip(box, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    const D2D1_RECT_F drawRect = D2D1::RectF(
        box.left - scrollOffsetPx, box.top + offsetY,
        box.left - scrollOffsetPx + std::max(boxW, textW + 16.0f), box.bottom + offsetY);
    dc->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()), m_lyricBarFmt.Get(), drawRect, txtBr.Get());

    if (useFadeMask) dc->PopLayer();
    else dc->PopAxisAlignedClip();
}

void IslandWindow::DrawCompactContent(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float alpha, float scale) {
    if (!dc || !m_ctx || alpha <= 0.005f) return;
    const auto& cfg = m_ctx->ConfigMgr().Config();
    const bool showClock = (cfg.islandShowClock != 0);
    const bool showBattery = (cfg.islandShowBattery != 0) && m_hasBattery;

    const float cx = (rect.left + rect.right) * 0.5f;
    const float cy = (rect.top + rect.bottom) * 0.5f;

    D2D1::Matrix3x2F prevXf;
    dc->GetTransform(&prevXf);
    dc->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale, D2D1::Point2F(cx, cy)) * prevXf);

    const float fixedW = m_width.target;
    const float left = cx - fixedW * 0.5f;
    const float right = cx + fixedW * 0.5f;

    // 实时 iOS Live Activity Toast（如验证码复制/新邮件/喝水提示）
    if (!m_toastText.empty() && m_compactTextFmt) {
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> dotBr, txtBr;
        if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(kIosGreen.r, kIosGreen.g, kIosGreen.b, alpha), &dotBr))) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(left + 16.0f, cy), 3.8f, 3.8f), dotBr.Get());
        }
        if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f * alpha), &txtBr))) {
            dc->DrawTextW(m_toastText.c_str(), static_cast<UINT32>(m_toastText.size()),
                          m_compactTextFmt.Get(), D2D1::RectF(left + 26.0f, cy - 10.0f, right - 12.0f, cy + 10.0f), txtBr.Get());
        }
        dc->SetTransform(prevXf);
        return;
    }

    if (m_petEnabled) {
        const float petX = (showClock || showBattery || m_focusRunning) ? (left + 21.0f) : cx;
        DrawCompanionPet(dc, petX, cy, 9.0f, alpha);
    }

    // 专注钟运行时在胶囊上用苹果橙/绿实时显示倒计时
    if (m_focusRunning && m_compactTextFmt) {
        const D2D1_COLOR_F fc = m_focusBreakMode ? kIosGreen : kIosOrange;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> txtBr;
        if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(fc.r, fc.g, fc.b, 0.98f * alpha), &txtBr))) {
            const std::wstring fStr = FormatTimeSec(static_cast<double>(m_focusRemainSec));
            const float tLeft = m_petEnabled ? (left + 38.0f) : (left + 16.0f);
            dc->DrawTextW(fStr.c_str(), static_cast<UINT32>(fStr.size()), m_compactTextFmt.Get(),
                          D2D1::RectF(tLeft, cy - 10.0f, tLeft + 54.0f, cy + 10.0f), txtBr.Get());
        }
    } else if (showClock && m_compactTextFmt) {
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> txtBr;
        if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.95f * alpha), &txtBr))) {
            const float timeLeft = m_petEnabled ? (left + 38.0f) : (left + 16.0f);
            dc->DrawTextW(m_compactTimeText.c_str(), static_cast<UINT32>(m_compactTimeText.size()),
                          m_compactTextFmt.Get(), D2D1::RectF(timeLeft, cy - 10.0f, timeLeft + 52.0f, cy + 10.0f), txtBr.Get());
        }
    }

    if (showBattery) {
        DrawBatteryBadge(dc, right - 12.0f, cy, alpha);
    }

    dc->SetTransform(prevXf);
}

void IslandWindow::DrawMusicBarContent(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float alpha, float scale) {
    if (!dc || !m_ctx || alpha <= 0.005f) return;
    using Microsoft::WRL::ComPtr;
    const auto& ms = m_ctx->Media().State();

    const float cx = (rect.left + rect.right) * 0.5f;
    const float cy = (rect.top + rect.bottom) * 0.5f;

    D2D1::Matrix3x2F prevXf;
    dc->GetTransform(&prevXf);
    dc->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale, D2D1::Point2F(cx, cy)) * prevXf);

    const float barW = std::clamp(m_musicBarDesiredW, kMusicBarMinW, kMusicBarMaxW);
    const float left = cx - barW * 0.5f;
    const float right = cx + barW * 0.5f;

    const float coverSize = 23.0f;
    const D2D1_RECT_F coverRect = D2D1::RectF(left + 9.0f, cy - coverSize * 0.5f, left + 9.0f + coverSize, cy + coverSize * 0.5f);

    ComPtr<ID2D1RoundedRectangleGeometry> cGeo;
    ComPtr<ID2D1Layer> cLayer;
    bool cClip = false;
    if (SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreateRoundedRectangleGeometry(D2D1::RoundedRect(coverRect, 6.0f, 6.0f), &cGeo)) &&
        SUCCEEDED(dc->CreateLayer(&cLayer))) {
        dc->PushLayer(D2D1::LayerParameters1(coverRect, cGeo.Get()), cLayer.Get());
        cClip = true;
    }
    if (ms.coverBitmap) {
        dc->DrawBitmap(ms.coverBitmap, coverRect, alpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    } else {
        ComPtr<ID2D1SolidColorBrush> phBr;
        if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(0.18f, 0.20f, 0.26f, alpha), &phBr))) {
            dc->FillRectangle(coverRect, phBr.Get());
        }
    }
    if (cClip) dc->PopLayer();

    float textLeft = coverRect.right + 9.0f;
    if (m_petEnabled) {
        DrawCompanionPet(dc, coverRect.right + 15.0f, cy, 8.8f, alpha);
        textLeft = coverRect.right + 29.0f;
    }

    const float vizX = right - 13.0f - 16.6f;
    DrawAudioVisualizer(dc, vizX, cy, 14.0f, alpha, ms.coverAccent);

    const D2D1_RECT_F lyricBox = D2D1::RectF(textLeft, cy - 11.0f, std::max(textLeft + 24.0f, vizX - 10.0f), cy + 11.0f);
    const float boxW = lyricBox.right - lyricBox.left;
    const float currW = MeasureTextWidthDip(m_currLyricLine, m_lyricBarFmt.Get());

    float scrollPx = 0.0f;
    if (currW > boxW + 2.0f) {
        const float maxScroll = currW - boxW + 12.0f;
        const float pauseStart = 0.9f, speed = 26.0f, travelSec = maxScroll / speed, pauseEnd = 1.1f;
        const float cycle = pauseStart + travelSec + pauseEnd + 0.6f;
        const float t = std::fmod(m_lyricMarqueePhase, cycle);
        if (t > pauseStart && t < pauseStart + travelSec) scrollPx = (t - pauseStart) * speed;
        else if (t >= pauseStart + travelSec && t < pauseStart + travelSec + pauseEnd) scrollPx = maxScroll;
        else if (t >= pauseStart + travelSec + pauseEnd) scrollPx = maxScroll * (1.0f - EaseInOutCubic((t - (pauseStart + travelSec + pauseEnd)) / 0.6f));
    }

    const float tr = EaseOutCubic(m_lyricTransition);
    if (!m_outgoingLyricLine.empty() && tr < 0.99f) {
        DrawScrollingLyricSingleLine(dc, lyricBox, m_outgoingLyricLine, alpha * (1.0f - tr), -7.5f * tr, 0.0f);
    }
    DrawScrollingLyricSingleLine(dc, lyricBox, m_currLyricLine, alpha * tr, 7.5f * (1.0f - tr), scrollPx);

    dc->SetTransform(prevXf);
}

D2D1_RECT_F IslandWindow::TabRect(const D2D1_RECT_F& cardRect, int index) const {
    const float barLeft = cardRect.left + 16.0f;
    const float barRight = cardRect.right - 46.0f;
    const float tabW = (barRight - barLeft) / static_cast<float>(kTabCount);
    return D2D1::RectF(
        barLeft + tabW * static_cast<float>(index),
        cardRect.top + 12.0f,
        barLeft + tabW * static_cast<float>(index + 1),
        cardRect.top + 36.0f);
}

D2D1_RECT_F IslandWindow::PinBtnRect(const D2D1_RECT_F& cardRect) const {
    return D2D1::RectF(cardRect.right - 38.0f, cardRect.top + 12.0f, cardRect.right - 14.0f, cardRect.top + 36.0f);
}

D2D1_RECT_F IslandWindow::ContentBodyRect(const D2D1_RECT_F& cardRect) const {
    return D2D1::RectF(cardRect.left + 16.0f, cardRect.top + 44.0f, cardRect.right - 16.0f, cardRect.bottom - 14.0f);
}

void IslandWindow::DrawTabBar(ID2D1DeviceContext* dc, const D2D1_RECT_F& cardRect, float alpha) {
    using Microsoft::WRL::ComPtr;
    const D2D1_RECT_F segBg = D2D1::RectF(cardRect.left + 14.0f, cardRect.top + 10.0f, cardRect.right - 44.0f, cardRect.top + 38.0f);

    ComPtr<ID2D1SolidColorBrush> trackBr, pillBr, activeTxt, idleTxt;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.065f * alpha), &trackBr);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.17f * alpha), &pillBr);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f * alpha), &activeTxt);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.56f * alpha), &idleTxt);

    if (m_tabLensReady && m_tabLensOutD2dBmp) {
        // 先绘制底座轨道与经过 LiquidGlassLensEffect 折射后的液态玻璃滑块
        if (trackBr) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(segBg, 14.0f, 14.0f), trackBr.Get());
        }
        constexpr float kStripLeft = 8.0f;
        constexpr float kStripTop = 4.0f;
        const float kStripW = kExpandedW - 48.0f;
        constexpr float kStripH = 40.0f;
        const D2D1_RECT_F stripDst = D2D1::RectF(
            cardRect.left + kStripLeft,
            cardRect.top + kStripTop,
            cardRect.left + kStripLeft + kStripW,
            cardRect.top + kStripTop + kStripH);
        dc->DrawBitmap(m_tabLensOutD2dBmp.Get(), stripDst, alpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);

        // 全部 6 个页签文字清晰叠绘，确保所有功能页签（总览/音乐/剪贴板/待办/AI/邮件）100% 清晰可见且可切换
        const int highlightIdx = (m_hoveredTab >= 0 && m_hoveredTab < kTabCount)
            ? m_hoveredTab : static_cast<int>(m_activeTab);
        for (int i = 0; i < kTabCount; ++i) {
            const D2D1_RECT_F tr = TabRect(cardRect, i);
            const bool isHi = (i == highlightIdx || static_cast<int>(m_activeTab) == i);
            if (m_tabFmt && (isHi ? activeTxt : idleTxt)) {
                dc->DrawTextW(kTabNames[i], static_cast<UINT32>(wcslen(kTabNames[i])),
                              m_tabFmt.Get(), tr, isHi ? activeTxt.Get() : idleTxt.Get());
            }
        }
    } else {
        if (trackBr) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(segBg, 14.0f, 14.0f), trackBr.Get());
        }
        const D2D1_RECT_F firstR = TabRect(cardRect, 0);
        const float tabW = firstR.right - firstR.left;
        const D2D1_RECT_F pillR = D2D1::RectF(
            cardRect.left + m_tabPillX.value + 1.0f,
            firstR.top + 1.0f,
            cardRect.left + m_tabPillX.value + tabW - 1.0f,
            firstR.bottom - 1.0f);
        if (pillBr) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(pillR, 11.0f, 11.0f), pillBr.Get());
        }
        for (int i = 0; i < kTabCount; ++i) {
            const D2D1_RECT_F tr = TabRect(cardRect, i);
            const bool isActive = (static_cast<int>(m_activeTab) == i);
            if (m_tabFmt && (isActive ? activeTxt : idleTxt)) {
                dc->DrawTextW(kTabNames[i], static_cast<UINT32>(wcslen(kTabNames[i])),
                              m_tabFmt.Get(), tr, isActive ? activeTxt.Get() : idleTxt.Get());
            }
        }
    }

    // 右上角矢量图钉按钮（未固定 42° 线框，固定后竖直暖橙填充 + 微光晕）
    const D2D1_RECT_F pinR = PinBtnRect(cardRect);
    DrawVectorPinIcon(dc, pinR, m_pinned, alpha);
}

void IslandWindow::DrawExpandedCard(ID2D1DeviceContext* dc, const D2D1_RECT_F& cardRect, float alpha) {
    if (!dc || !m_ctx || alpha <= 0.005f) return;
    DrawTabBar(dc, cardRect, alpha);
    const D2D1_RECT_F body = ContentBodyRect(cardRect);
    switch (m_activeTab) {
    case Tab::Overview:  DrawOverviewTab(dc, body, alpha); break;
    case Tab::Music:     DrawMusicTab(dc, body, alpha); break;
    case Tab::Clipboard: DrawClipboardTab(dc, body, alpha); break;
    case Tab::Notes:     DrawNotesTab(dc, body, alpha); break;
    case Tab::AiQuota:   DrawAiQuotaTab(dc, body, alpha); break;
    case Tab::Mail:      DrawMailTab(dc, body, alpha); break;
    }
}

void IslandWindow::DrawOverviewTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& body, float alpha) {
    using Microsoft::WRL::ComPtr;
    const float gap = 8.0f;
    const float midX = (body.left + body.right) * 0.5f;
    const float midY = body.top + (body.bottom - body.top) * 0.50f;

    const D2D1_RECT_F tl = D2D1::RectF(body.left, body.top, midX - gap * 0.5f, midY - gap * 0.5f);
    const D2D1_RECT_F tr = D2D1::RectF(midX + gap * 0.5f, body.top, body.right, midY - gap * 0.5f);
    const D2D1_RECT_F bl = D2D1::RectF(body.left, midY + gap * 0.5f, midX - gap * 0.5f, body.bottom);
    const D2D1_RECT_F br = D2D1::RectF(midX + gap * 0.5f, midY + gap * 0.5f, body.right, body.bottom);

    DrawBentoCard(dc, tl, 16.0f, alpha);
    DrawBentoCard(dc, tr, 16.0f, alpha, false, D2D1::ColorF(0.37f, 0.36f, 0.90f, 0.065f));
    DrawBentoCard(dc, bl, 16.0f, alpha, false, D2D1::ColorF(1.0f, 0.624f, 0.039f, 0.075f));
    DrawBentoCard(dc, br, 16.0f, alpha, false, D2D1::ColorF(0.039f, 0.518f, 1.0f, 0.085f));

    ComPtr<ID2D1SolidColorBrush> whiteBr, subBr, trackBr;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f * alpha), &whiteBr);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.557f, 0.557f, 0.576f, alpha), &subBr); // Apple #8E8E93
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f * alpha), &trackBr);

    // 1. 左上：大时钟 + 日期 + 陪伴小人 + CapsLock/电量
    if (whiteBr && m_bigClockFmt) {
        dc->DrawTextW(m_compactTimeText.c_str(), static_cast<UINT32>(m_compactTimeText.size()),
                      m_bigClockFmt.Get(), D2D1::RectF(tl.left + 12.0f, tl.top + 8.0f, tl.right - 46.0f, tl.top + 42.0f), whiteBr.Get());
    }
    if (subBr && m_subFmt) {
        const bool capsOn = (GetKeyState(VK_CAPITAL) & 1) != 0;
        std::wstring subLine = m_compactDateText + (capsOn ? L" · CAPS" : L"");
        if (m_ctx) {
            const auto st = m_ctx->ScreenTime().GetTodaySummary(1);
            const uint64_t mins = st.totalSeconds / 60;
            wchar_t stBuf[32]{};
            if (mins >= 60) {
                swprintf_s(stBuf, L" · %lluh%llum", mins / 60, mins % 60);
            } else {
                swprintf_s(stBuf, L" · %llum", mins);
            }
            subLine += stBuf;
        }
        dc->DrawTextW(subLine.c_str(), static_cast<UINT32>(subLine.size()),
                      m_subFmt.Get(), D2D1::RectF(tl.left + 12.0f, tl.top + 44.0f, tl.right - 42.0f, tl.bottom - 8.0f), subBr.Get());
    }
    if (m_petEnabled) {
        const float px = tl.right - 22.0f;
        const float py = (tl.top + tl.bottom) * 0.5f;
        DrawCompanionPet(dc, px, py, 12.5f, alpha);
        const D2D1_RECT_F liveCap = CurrentCapsuleRectDip();
        m_petCenterDipX = (liveCap.left + liveCap.right) * 0.5f - kExpandedW * 0.5f + px;
        m_petCenterDipY = (liveCap.top + liveCap.bottom) * 0.5f - kExpandedH * 0.5f + py;
    }

    // 2. 右上：系统性能（6px 精致圆角渐变轨：CPU 苹果蓝青 #0A84FF->#5AC8FA；内存 柔和靛紫 #5E5CE6->#BF5AF2）
    auto drawMetricBar = [&](float yTop, const std::wstring& label, const std::wstring& valStr, float pct,
                             D2D1_COLOR_F colA, D2D1_COLOR_F colB) {
        if (subBr && m_subFmt) {
            dc->DrawTextW(label.c_str(), static_cast<UINT32>(label.size()), m_subFmt.Get(),
                          D2D1::RectF(tr.left + 12.0f, yTop, tr.left + 64.0f, yTop + 15.0f), subBr.Get());
        }
        if (whiteBr && m_subFmt) {
            m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            dc->DrawTextW(valStr.c_str(), static_cast<UINT32>(valStr.size()), m_subFmt.Get(),
                          D2D1::RectF(tr.left + 60.0f, yTop, tr.right - 12.0f, yTop + 15.0f), whiteBr.Get());
            m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
        const D2D1_RECT_F bar = D2D1::RectF(tr.left + 12.0f, yTop + 18.0f, tr.right - 12.0f, yTop + 24.0f);
        if (trackBr) dc->FillRoundedRectangle(D2D1::RoundedRect(bar, 3.0f, 3.0f), trackBr.Get());
        if (pct >= 85.0f) { colA = kIosRed; colB = D2D1::ColorF(1.0f, 0.42f, 0.36f, 1.0f); }
        else if (pct >= 70.0f) { colA = kIosOrange; colB = D2D1::ColorF(1.0f, 0.78f, 0.26f, 1.0f); }
        const float fw = std::max(6.0f, (bar.right - bar.left) * std::clamp(pct / 100.0f, 0.0f, 1.0f));
        const D2D1_RECT_F fillR = D2D1::RectF(bar.left, bar.top, bar.left + fw, bar.bottom);
        D2D1_GRADIENT_STOP stops[2]{
            { 0.0f, D2D1::ColorF(colA.r, colA.g, colA.b, alpha) },
            { 1.0f, D2D1::ColorF(colB.r, colB.g, colB.b, alpha) }
        };
        ComPtr<ID2D1GradientStopCollection> sc;
        ComPtr<ID2D1LinearGradientBrush> gradBr;
        if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 2, &sc)) &&
            SUCCEEDED(dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(fillR.left, fillR.top), D2D1::Point2F(fillR.right, fillR.top)),
                sc.Get(), &gradBr))) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(fillR, 3.0f, 3.0f), gradBr.Get());
        }
    };
    wchar_t cpuVal[24]{}, ramVal[32]{};
    swprintf_s(cpuVal, L"%.0f%%", m_cpuPercent);
    swprintf_s(ramVal, L"%.1f/%.0fG", m_ramUsedGb, m_ramTotalGb);
    drawMetricBar(tr.top + 10.0f, L"CPU", cpuVal, m_cpuPercent,
                  D2D1::ColorF(0.039f, 0.518f, 1.0f, 1.0f), D2D1::ColorF(0.353f, 0.784f, 0.980f, 1.0f));
    drawMetricBar(tr.top + 42.0f, L"内存", ramVal, m_ramPercent,
                  D2D1::ColorF(0.369f, 0.361f, 0.902f, 1.0f), D2D1::ColorF(0.749f, 0.353f, 0.949f, 1.0f));

    // 3. 左下：番茄专注钟（纯白苹果胶囊「开始」+ 紧凑圆形矢量「↺」重置按钮）
    if (subBr && m_subFmt) {
        const std::wstring fl = m_focusBreakMode ? L"休息倒计时" : L"番茄专注";
        dc->DrawTextW(fl.c_str(), static_cast<UINT32>(fl.size()), m_subFmt.Get(),
                      D2D1::RectF(bl.left + 12.0f, bl.top + 8.0f, bl.right - 12.0f, bl.top + 22.0f), subBr.Get());
    }
    {
        const D2D1_COLOR_F fc = m_focusRunning ? (m_focusBreakMode ? kIosGreen : kIosOrange) : D2D1::ColorF(1, 1, 1, 0.96f);
        ComPtr<ID2D1SolidColorBrush> fBr;
        if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(fc.r, fc.g, fc.b, alpha), &fBr)) && m_bigClockFmt) {
            const std::wstring ft = FormatTimeSec(static_cast<double>(m_focusRemainSec));
            dc->DrawTextW(ft.c_str(), static_cast<UINT32>(ft.size()), m_bigClockFmt.Get(),
                          D2D1::RectF(bl.left + 12.0f, bl.top + 24.0f, bl.left + 114.0f, bl.bottom - 10.0f), fBr.Get());
        }
    }
    const D2D1_RECT_F focusToggleBtn = D2D1::RectF(bl.right - 88.0f, bl.bottom - 31.0f, bl.right - 40.0f, bl.bottom - 9.0f);
    const D2D1_RECT_F focusResetBtn = D2D1::RectF(bl.right - 34.0f, bl.bottom - 31.0f, bl.right - 12.0f, bl.bottom - 9.0f);
    DrawActionPill(dc, focusToggleBtn, m_focusRunning ? L"暂停" : L"开始", m_microFmt.Get(),
                   m_focusRunning ? D2D1::ColorF(kIosOrange.r, kIosOrange.g, kIosOrange.b, 0.24f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f),
                   m_focusRunning ? kIosOrange : D2D1::ColorF(0.039f, 0.039f, 0.047f, 1.0f), alpha);
    DrawCircleIconButton(dc, focusResetBtn, alpha, false);

    // 4. 右下：每日喝水打卡（清透海蓝水波渐变条 + 冰蓝玻璃胶囊 + 圆形矢量撤销按钮）
    m_hydration.EnsureToday();
    wchar_t hStr[32]{};
    swprintf_s(hStr, L"%d / %d ml", m_hydration.CurrentMl(), m_hydration.GoalMl());
    if (subBr && m_subFmt) {
        dc->DrawTextW(L"今日喝水", 4, m_subFmt.Get(), D2D1::RectF(br.left + 12.0f, br.top + 8.0f, br.left + 80.0f, br.top + 22.0f), subBr.Get());
    }
    if (whiteBr && m_subFmt) {
        m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        dc->DrawTextW(hStr, static_cast<UINT32>(wcslen(hStr)), m_subFmt.Get(),
                      D2D1::RectF(br.left + 72.0f, br.top + 8.0f, br.right - 12.0f, br.top + 22.0f), whiteBr.Get());
        m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    }
    const D2D1_RECT_F hBar = D2D1::RectF(br.left + 12.0f, br.top + 28.0f, br.right - 12.0f, br.top + 34.0f);
    if (trackBr) dc->FillRoundedRectangle(D2D1::RoundedRect(hBar, 3.0f, 3.0f), trackBr.Get());
    {
        const float ratio = std::clamp(static_cast<float>(m_hydration.CurrentMl()) / static_cast<float>(m_hydration.GoalMl()), 0.0f, 1.0f);
        if (ratio > 0.005f) {
            const float fw = std::max(6.0f, (hBar.right - hBar.left) * ratio);
            const D2D1_RECT_F fillR = D2D1::RectF(hBar.left, hBar.top, hBar.left + fw, hBar.bottom);
            D2D1_GRADIENT_STOP wStops[3]{
                { 0.0f, D2D1::ColorF(0.039f, 0.518f, 1.0f, alpha) },
                { 0.55f, D2D1::ColorF(0.196f, 0.678f, 0.902f, alpha) },
                { 1.0f, D2D1::ColorF(0.392f, 0.824f, 1.0f, alpha) }
            };
            ComPtr<ID2D1GradientStopCollection> wsc;
            ComPtr<ID2D1LinearGradientBrush> wBr;
            if (SUCCEEDED(dc->CreateGradientStopCollection(wStops, 3, &wsc)) &&
                SUCCEEDED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(fillR.left, fillR.top), D2D1::Point2F(fillR.right, fillR.top)),
                    wsc.Get(), &wBr))) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(fillR, 3.0f, 3.0f), wBr.Get());
            }
        }
    }
    const D2D1_RECT_F sipAddBtn = D2D1::RectF(br.left + 12.0f, br.bottom - 31.0f, br.left + 88.0f, br.bottom - 9.0f);
    const D2D1_RECT_F sipUndoBtn = D2D1::RectF(br.right - 34.0f, br.bottom - 31.0f, br.right - 12.0f, br.bottom - 9.0f);
    DrawActionPill(dc, sipAddBtn, L"+150 ml", m_microFmt.Get(),
                   D2D1::ColorF(0.196f, 0.678f, 0.902f, 0.24f), D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f), alpha);
    {
        ComPtr<ID2D1SolidColorBrush> iceRim;
        if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(0.392f, 0.824f, 1.0f, 0.42f * alpha), &iceRim))) {
            const float rad = (sipAddBtn.bottom - sipAddBtn.top) * 0.5f;
            dc->DrawRoundedRectangle(D2D1::RoundedRect(sipAddBtn, rad, rad), iceRim.Get(), 0.9f);
        }
    }
    DrawCircleIconButton(dc, sipUndoBtn, alpha, true);
}

D2D1_RECT_F IslandWindow::MusicSeekBarHitRect(const D2D1_RECT_F& body) const {
    return D2D1::RectF(body.left + 4.0f, body.bottom - 52.0f, body.right - 4.0f, body.bottom - 34.0f);
}
D2D1_RECT_F IslandWindow::MusicPrevBtnRect(const D2D1_RECT_F& body) const {
    const float cx = (body.left + body.right) * 0.5f;
    const float cy = body.bottom - 18.0f;
    return D2D1::RectF(cx - 64.0f - 16.0f, cy - 16.0f, cx - 64.0f + 16.0f, cy + 16.0f);
}
D2D1_RECT_F IslandWindow::MusicPlayBtnRect(const D2D1_RECT_F& body) const {
    const float cx = (body.left + body.right) * 0.5f;
    const float cy = body.bottom - 18.0f;
    return D2D1::RectF(cx - 18.0f, cy - 18.0f, cx + 18.0f, cy + 18.0f);
}
D2D1_RECT_F IslandWindow::MusicNextBtnRect(const D2D1_RECT_F& body) const {
    const float cx = (body.left + body.right) * 0.5f;
    const float cy = body.bottom - 18.0f;
    return D2D1::RectF(cx + 64.0f - 16.0f, cy - 16.0f, cx + 64.0f + 16.0f, cy + 16.0f);
}

void IslandWindow::DrawMusicTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& body, float alpha) {
    using Microsoft::WRL::ComPtr;
    const auto& media = m_ctx->Media();
    const auto& ms = media.State();

    const float coverSize = 56.0f;
    const D2D1_RECT_F coverRect = D2D1::RectF(body.left + 4.0f, body.top + 4.0f, body.left + 4.0f + coverSize, body.top + 4.0f + coverSize);

    if (ms.hasCoverAccent) {
        ComPtr<ID2D1SolidColorBrush> glowBr;
        if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(ms.coverAccent.r, ms.coverAccent.g, ms.coverAccent.b, 0.24f * alpha), &glowBr))) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(coverRect.left - 3.0f, coverRect.top - 2.0f, coverRect.right + 3.0f, coverRect.bottom + 4.0f), 16.0f, 16.0f), glowBr.Get());
        }
    }
    {
        ComPtr<ID2D1RoundedRectangleGeometry> cGeo;
        ComPtr<ID2D1Layer> cLayer;
        bool cClip = false;
        if (SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreateRoundedRectangleGeometry(D2D1::RoundedRect(coverRect, 14.0f, 14.0f), &cGeo)) &&
            SUCCEEDED(dc->CreateLayer(&cLayer))) {
            dc->PushLayer(D2D1::LayerParameters1(coverRect, cGeo.Get()), cLayer.Get());
            cClip = true;
        }
        if (ms.coverBitmap) {
            dc->DrawBitmap(ms.coverBitmap, coverRect, alpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        } else {
            ComPtr<ID2D1SolidColorBrush> phBr;
            if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(0.14f, 0.16f, 0.22f, alpha), &phBr))) {
                dc->FillRectangle(coverRect, phBr.Get());
            }
        }
        if (cClip) dc->PopLayer();
    }

    float rightEdge = body.right - 4.0f;
    if (ms.hasSession) {
        DrawAudioVisualizer(dc, rightEdge - 18.0f, coverRect.top + 20.0f, 18.0f, alpha, ms.coverAccent);
        rightEdge -= 28.0f;
    }

    ComPtr<ID2D1SolidColorBrush> titleBr, artistBr;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f * alpha), &titleBr);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.60f * alpha), &artistBr);
    const float metaLeft = coverRect.right + 14.0f;
    if (titleBr && m_titleFmt) {
        dc->DrawTextW(ms.title.c_str(), static_cast<UINT32>(ms.title.size()), m_titleFmt.Get(),
                      D2D1::RectF(metaLeft, coverRect.top + 8.0f, rightEdge, coverRect.top + 30.0f), titleBr.Get());
    }
    if (artistBr && m_bodyFmt) {
        dc->DrawTextW(ms.artist.c_str(), static_cast<UINT32>(ms.artist.size()), m_bodyFmt.Get(),
                      D2D1::RectF(metaLeft, coverRect.top + 30.0f, rightEdge, coverRect.top + 50.0f), artistBr.Get());
    }

    // 中部 3 行高亮同步歌词（260ms 垂直轻推）
    const D2D1_RECT_F lyricZone = D2D1::RectF(body.left + 4.0f, coverRect.bottom + 6.0f, body.right - 4.0f, body.bottom - 56.0f);
    dc->PushAxisAlignedClip(lyricZone, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    const float lyrMidY = (lyricZone.top + lyricZone.bottom) * 0.5f;
    const float tr = EaseOutCubic(m_lyricTransition);
    const float slideShift = 8.5f * (1.0f - tr);

    if (media.HasLyrics()) {
        ComPtr<ID2D1SolidColorBrush> currBr, subBr;
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f * alpha * (0.35f + 0.65f * tr)), &currBr);
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.36f * alpha), &subBr);
        if (!m_prevLyricLine.empty() && subBr && m_centerSubFmt) {
            dc->DrawTextW(m_prevLyricLine.c_str(), static_cast<UINT32>(m_prevLyricLine.size()), m_centerSubFmt.Get(),
                          D2D1::RectF(lyricZone.left, lyrMidY - 22.0f + slideShift * 0.6f, lyricZone.right, lyrMidY - 7.0f + slideShift * 0.6f), subBr.Get());
        }
        if (!m_currLyricLine.empty() && currBr && m_centerBoldFmt) {
            dc->DrawTextW(m_currLyricLine.c_str(), static_cast<UINT32>(m_currLyricLine.size()), m_centerBoldFmt.Get(),
                          D2D1::RectF(lyricZone.left, lyrMidY - 8.0f + slideShift, lyricZone.right, lyrMidY + 8.0f + slideShift), currBr.Get());
        }
        if (!m_nextLyricLine.empty() && subBr && m_centerSubFmt) {
            dc->DrawTextW(m_nextLyricLine.c_str(), static_cast<UINT32>(m_nextLyricLine.size()), m_centerSubFmt.Get(),
                          D2D1::RectF(lyricZone.left, lyrMidY + 7.0f + slideShift * 0.6f, lyricZone.right, lyrMidY + 22.0f + slideShift * 0.6f), subBr.Get());
        }
    } else if (artistBr && m_centerSubFmt) {
        const std::wstring hint = ms.hasSession ? L"暂无同步歌词" : L"打开网易云 / QQ音乐 / 浏览器播放即可同步";
        dc->DrawTextW(hint.c_str(), static_cast<UINT32>(hint.size()), m_centerSubFmt.Get(), lyricZone, artistBr.Get());
    }
    dc->PopAxisAlignedClip();

    // 粗胶囊可拖动进度条
    const D2D1_RECT_F seekHit = MusicSeekBarHitRect(body);
    const float trackLeft = seekHit.left + 36.0f;
    const float trackRight = seekHit.right - 36.0f;
    const float trackCy = (seekHit.top + seekHit.bottom) * 0.5f;
    const float trackH = std::clamp(m_seekThickness.value, 4.5f, 7.5f);
    const float trackR = trackH * 0.5f;

    const double posSec = media.CurrentPositionSec();
    const double durSec = ms.hasTimeline ? ms.durationSec : 0.0;
    const float progress = (durSec > 0.1) ? std::clamp(static_cast<float>(posSec / durSec), 0.0f, 1.0f) : 0.0f;

    ComPtr<ID2D1SolidColorBrush> trackBgBr, trackFillBr;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f * alpha), &trackBgBr);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.94f * alpha), &trackFillBr);
    if (trackBgBr) dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(trackLeft, trackCy - trackR, trackRight, trackCy + trackR), trackR, trackR), trackBgBr.Get());
    if (trackFillBr && progress > 0.001f) {
        const float fr = std::min(trackRight, trackLeft + std::max(trackH, (trackRight - trackLeft) * progress));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(trackLeft, trackCy - trackR, fr, trackCy + trackR), trackR, trackR), trackFillBr.Get());
    }
    if (artistBr && m_subFmt) {
        const std::wstring cStr = FormatTimeSec(posSec), dStr = FormatTimeSec(durSec);
        dc->DrawTextW(cStr.c_str(), static_cast<UINT32>(cStr.size()), m_subFmt.Get(), D2D1::RectF(seekHit.left, trackCy - 8.0f, trackLeft - 4.0f, trackCy + 8.0f), artistBr.Get());
        m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        dc->DrawTextW(dStr.c_str(), static_cast<UINT32>(dStr.size()), m_subFmt.Get(), D2D1::RectF(trackRight + 4.0f, trackCy - 8.0f, seekHit.right, trackCy + 8.0f), artistBr.Get());
        m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    }

    // 播放控制按钮（上一首 / 播放暂停 / 下一首）
    const D2D1_RECT_F btns[3] = { MusicPrevBtnRect(body), MusicPlayBtnRect(body), MusicNextBtnRect(body) };
    for (int i = 0; i < 3; ++i) {
        const D2D1_RECT_F& br = btns[i];
        const float bcx = (br.left + br.right) * 0.5f, bcy = (br.top + br.bottom) * 0.5f;
        D2D1::Matrix3x2F prev;
        dc->GetTransform(&prev);
        dc->SetTransform(D2D1::Matrix3x2F::Scale(m_btnScale[i].value, m_btnScale[i].value, D2D1::Point2F(bcx, bcy)) * prev);

        const float bgA = (i == 1) ? ((m_hoveredButton == 1) ? 0.24f : 0.14f) : ((m_hoveredButton == i) ? 0.14f : 0.0f);
        if (bgA > 0.005f) {
            ComPtr<ID2D1SolidColorBrush> pBr;
            if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, bgA * alpha), &pBr))) {
                const float r = (br.right - br.left) * 0.5f;
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bcx, bcy), r, r), pBr.Get());
            }
        }
        if (titleBr) {
            if (i == 0 || i == 2) {
                const float dir = (i == 0) ? -1.0f : 1.0f;
                for (int k = 0; k < 2; ++k) {
                    const float ox = (k == 0) ? (-3.2f * dir) : (3.2f * dir);
                    ComPtr<ID2D1PathGeometry> tri;
                    ComPtr<ID2D1GeometrySink> sink;
                    if (SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreatePathGeometry(&tri)) && SUCCEEDED(tri->Open(&sink))) {
                        sink->BeginFigure(D2D1::Point2F(bcx + ox + 4.0f * dir, bcy), D2D1_FIGURE_BEGIN_FILLED);
                        sink->AddLine(D2D1::Point2F(bcx + ox - 3.2f * dir, bcy - 5.0f));
                        sink->AddLine(D2D1::Point2F(bcx + ox - 3.2f * dir, bcy + 5.0f));
                        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                        sink->Close();
                        dc->FillGeometry(tri.Get(), titleBr.Get());
                    }
                }
            } else if (ms.isPlaying) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bcx - 5.4f, bcy - 6.8f, bcx - 1.6f, bcy + 6.8f), 1.5f, 1.5f), titleBr.Get());
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bcx + 1.6f, bcy - 6.8f, bcx + 5.4f, bcy + 6.8f), 1.5f, 1.5f), titleBr.Get());
            } else {
                ComPtr<ID2D1PathGeometry> tri;
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreatePathGeometry(&tri)) && SUCCEEDED(tri->Open(&sink))) {
                    sink->BeginFigure(D2D1::Point2F(bcx + 6.5f, bcy), D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddLine(D2D1::Point2F(bcx - 4.8f, bcy - 6.8f));
                    sink->AddLine(D2D1::Point2F(bcx - 4.8f, bcy + 6.8f));
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    sink->Close();
                    dc->FillGeometry(tri.Get(), titleBr.Get());
                }
            }
        }
        dc->SetTransform(prev);
    }
}

void IslandWindow::DrawClipboardTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& body, float alpha) {
    using Microsoft::WRL::ComPtr;
    const D2D1_RECT_F pauseBtn = D2D1::RectF(body.right - 108.0f, body.top, body.right - 50.0f, body.top + 20.0f);
    const D2D1_RECT_F clearBtn = D2D1::RectF(body.right - 44.0f, body.top, body.right, body.top + 20.0f);
    DrawActionPill(dc, pauseBtn, m_clipboard.IsPaused() ? L"已暂停" : L"监听中", m_microFmt.Get(),
                   m_clipboard.IsPaused() ? D2D1::ColorF(kIosOrange.r, kIosOrange.g, kIosOrange.b, 0.22f) : D2D1::ColorF(kIosGreen.r, kIosGreen.g, kIosGreen.b, 0.20f),
                   m_clipboard.IsPaused() ? kIosOrange : kIosGreen, alpha);
    DrawActionPill(dc, clearBtn, L"清空", m_microFmt.Get(), D2D1::ColorF(1, 1, 1, 0.10f), D2D1::ColorF(1, 1, 1, 0.72f), alpha);

    ComPtr<ID2D1SolidColorBrush> whiteBr, subBr;
    dc->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.94f * alpha), &whiteBr);
    dc->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.52f * alpha), &subBr);

    const auto& items = m_clipboard.Items();
    if (subBr && m_subFmt) {
        wchar_t hdr[48]{};
        swprintf_s(hdr, L"剪贴板历史（%zu 条 · 点击复制）", items.size());
        dc->DrawTextW(hdr, static_cast<UINT32>(wcslen(hdr)), m_subFmt.Get(), D2D1::RectF(body.left + 2.0f, body.top, body.right - 114.0f, body.top + 20.0f), subBr.Get());
    }

    if (items.empty()) {
        if (subBr && m_centerSubFmt) {
            dc->DrawTextW(L"暂无剪贴板记录，复制任意文本或验证码自动收录", 21, m_centerSubFmt.Get(),
                          D2D1::RectF(body.left, body.top + 32.0f, body.right, body.bottom), subBr.Get());
        }
        return;
    }

    constexpr int kVisibleRows = 4;
    const int maxScroll = std::max(0, static_cast<int>(items.size()) - kVisibleRows);
    m_clipScroll = std::clamp(m_clipScroll, 0, maxScroll);

    const float rowH = 31.0f, gap = 5.0f;
    float y = body.top + 26.0f;
    for (int i = 0; i < kVisibleRows && (m_clipScroll + i) < static_cast<int>(items.size()); ++i) {
        const size_t idx = static_cast<size_t>(m_clipScroll + i);
        const D2D1_RECT_F rowR = D2D1::RectF(body.left, y, body.right, y + rowH);
        const std::wstring otp = ExtractOtpCode(items[idx]);
        DrawBentoCard(dc, rowR, 10.0f, alpha, !otp.empty());

        float textLeft = rowR.left + 10.0f;
        if (!otp.empty()) {
            DrawActionPill(dc, D2D1::RectF(textLeft, y + 6.0f, textLeft + 38.0f, y + rowH - 6.0f),
                           L"OTP", m_microFmt.Get(), D2D1::ColorF(kIosGreen.r, kIosGreen.g, kIosGreen.b, 0.24f), kIosGreen, alpha);
            textLeft += 44.0f;
        }
        const std::wstring line = FlattenOneLine(items[idx], 56);
        if (whiteBr && m_bodyFmt) {
            dc->DrawTextW(line.c_str(), static_cast<UINT32>(line.size()), m_bodyFmt.Get(),
                          D2D1::RectF(textLeft, y, rowR.right - 34.0f, y + rowH), whiteBr.Get());
        }
        DrawActionPill(dc, D2D1::RectF(rowR.right - 26.0f, y + 6.0f, rowR.right - 6.0f, y + rowH - 6.0f),
                       L"×", m_microFmt.Get(), D2D1::ColorF(1, 1, 1, 0.08f), D2D1::ColorF(1, 1, 1, 0.65f), alpha);
        y += rowH + gap;
    }
}

void IslandWindow::DrawNotesTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& body, float alpha) {
    using Microsoft::WRL::ComPtr;
    const D2D1_RECT_F addFromClipBtn = D2D1::RectF(body.right - 116.0f, body.top, body.right, body.top + 20.0f);
    DrawActionPill(dc, addFromClipBtn, L"+ 从剪贴板添加", m_microFmt.Get(),
                   D2D1::ColorF(kIosBlue.r, kIosBlue.g, kIosBlue.b, 0.24f), kIosBlue, alpha);

    ComPtr<ID2D1SolidColorBrush> whiteBr, subBr, doneBr;
    dc->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.94f * alpha), &whiteBr);
    dc->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.50f * alpha), &subBr);
    dc->CreateSolidColorBrush(D2D1::ColorF(kIosGreen.r, kIosGreen.g, kIosGreen.b, alpha), &doneBr);

    const auto& items = m_notes.Items();
    if (subBr && m_subFmt) {
        wchar_t hdr[48]{};
        swprintf_s(hdr, L"待办与随手记（%zu 项 · 点击勾选）", items.size());
        dc->DrawTextW(hdr, static_cast<UINT32>(wcslen(hdr)), m_subFmt.Get(), D2D1::RectF(body.left + 2.0f, body.top, body.right - 122.0f, body.top + 20.0f), subBr.Get());
    }

    if (items.empty()) {
        if (subBr && m_centerSubFmt) {
            dc->DrawTextW(L"暂无待办，复制一句话后点击右上角「+ 从剪贴板添加」", 26, m_centerSubFmt.Get(),
                          D2D1::RectF(body.left, body.top + 32.0f, body.right, body.bottom), subBr.Get());
        }
        return;
    }

    constexpr int kVisibleRows = 4;
    const int maxScroll = std::max(0, static_cast<int>(items.size()) - kVisibleRows);
    m_noteScroll = std::clamp(m_noteScroll, 0, maxScroll);

    const float rowH = 31.0f, gap = 5.0f;
    float y = body.top + 26.0f;
    for (int i = 0; i < kVisibleRows && (m_noteScroll + i) < static_cast<int>(items.size()); ++i) {
        const size_t idx = static_cast<size_t>(m_noteScroll + i);
        const auto& n = items[idx];
        const D2D1_RECT_F rowR = D2D1::RectF(body.left, y, body.right, y + rowH);
        DrawBentoCard(dc, rowR, 10.0f, alpha);

        const float cy = y + rowH * 0.5f;
        if (n.done && doneBr) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(rowR.left + 16.0f, cy), 6.0f, 6.0f), doneBr.Get());
        } else if (subBr) {
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(rowR.left + 16.0f, cy), 6.0f, 6.0f), subBr.Get(), 1.2f);
        }

        const std::wstring line = FlattenOneLine(n.text, 56);
        if (m_bodyFmt && (n.done ? subBr : whiteBr)) {
            dc->DrawTextW(line.c_str(), static_cast<UINT32>(line.size()), m_bodyFmt.Get(),
                          D2D1::RectF(rowR.left + 30.0f, y, rowR.right - 34.0f, y + rowH), n.done ? subBr.Get() : whiteBr.Get());
        }
        DrawActionPill(dc, D2D1::RectF(rowR.right - 26.0f, y + 6.0f, rowR.right - 6.0f, y + rowH - 6.0f),
                       L"×", m_microFmt.Get(), D2D1::ColorF(1, 1, 1, 0.08f), D2D1::ColorF(1, 1, 1, 0.65f), alpha);
        y += rowH + gap;
    }
}

void IslandWindow::DrawAiQuotaTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& body, float alpha) {
    using Microsoft::WRL::ComPtr;
    const D2D1_RECT_F addBtn = D2D1::RectF(body.right - 108.0f, body.top, body.right - 28.0f, body.top + 22.0f);
    const D2D1_RECT_F refreshBtn = D2D1::RectF(body.right - 22.0f, body.top, body.right, body.top + 22.0f);
    DrawActionPill(dc, addBtn, L"+ 添加账号", m_microFmt.Get(),
                   D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.94f), D2D1::ColorF(0.039f, 0.039f, 0.047f, 1.0f), alpha);
    DrawActionPill(dc, refreshBtn, m_iconFmt ? L"\uE72C" : L"↻", m_iconFmt ? m_iconFmt.Get() : m_microFmt.Get(),
                   D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.09f), D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.85f), alpha);

    ComPtr<ID2D1SolidColorBrush> whiteBr, subBr, dimBr, trackBr;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.96f, 0.96f, 0.97f, alpha), &whiteBr);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.62f * alpha), &subBr);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.38f * alpha), &dimBr);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f * alpha), &trackBr);

    const auto snaps = m_ctx->Quota().Snapshots();
    if (subBr && m_subFmt) {
        wchar_t hdr[48]{};
        swprintf_s(hdr, L"AI 账号与额度（%zu 个）", snaps.size());
        dc->DrawTextW(hdr, static_cast<UINT32>(wcslen(hdr)), m_subFmt.Get(),
                      D2D1::RectF(body.left + 2.0f, body.top, body.right - 116.0f, body.top + 22.0f), subBr.Get());
    }

    if (snaps.empty()) {
        if (subBr && m_centerSubFmt) {
            dc->DrawTextW(L"支持 DeepSeek / OpenRouter / 硅基流动 / OneAPI 实时余额及订阅周期追踪", 42,
                          m_centerSubFmt.Get(), D2D1::RectF(body.left, body.top + 38.0f, body.right, body.top + 68.0f), subBr.Get());
        }
        const D2D1_RECT_F emptyAddBtn = D2D1::RectF((body.left + body.right) * 0.5f - 66.0f, body.top + 80.0f,
                                                    (body.left + body.right) * 0.5f + 66.0f, body.top + 108.0f);
        DrawActionPill(dc, emptyAddBtn, L"+ 添加 AI 账号", m_microFmt.Get(),
                       D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f), D2D1::ColorF(0.039f, 0.039f, 0.047f, 1.0f), alpha);
        return;
    }

    constexpr int kVisibleRows = 3;
    const int maxScroll = std::max(0, static_cast<int>(snaps.size()) - kVisibleRows);
    m_aiScroll = std::clamp(m_aiScroll, 0, maxScroll);

    const float rowH = 44.0f, gap = 6.0f;
    float y = body.top + 28.0f;
    for (int i = 0; i < kVisibleRows && (m_aiScroll + i) < static_cast<int>(snaps.size()); ++i) {
        const auto& s = snaps[static_cast<size_t>(m_aiScroll + i)];
        const D2D1_RECT_F rowR = D2D1::RectF(body.left, y, body.right, y + rowH);
        DrawBentoCard(dc, rowR, 14.0f, alpha, false, D2D1::ColorF(0.45f, 0.42f, 0.96f, 0.07f));

        std::wstring leftTitle = s.name;
        if (!s.maskedKey.empty()) {
            leftTitle += L"  " + s.maskedKey;
        } else if (!s.detailText.empty() && s.mode == 3) {
            leftTitle += L" · " + s.detailText;
        }
        if (whiteBr && m_bodyFmt) {
            dc->DrawTextW(leftTitle.c_str(), static_cast<UINT32>(leftTitle.size()), m_bodyFmt.Get(),
                          D2D1::RectF(rowR.left + 12.0f, y + 4.0f, rowR.left + 210.0f, y + 22.0f), whiteBr.Get());
        }

        const bool isSub = (s.mode == 3);
        const float rightBtnSpan = isSub ? 52.0f : 26.0f;
        wchar_t valBuf[80]{};
        if (s.ok) {
            if (isSub) {
                swprintf_s(valBuf, L"%ls · %.0f/%.0f", s.resetText.c_str(), s.used, s.limit);
            } else {
                swprintf_s(valBuf, L"%ls%.2f · %ls", s.unit.c_str(), s.remaining, s.updatedTimeText.c_str());
            }
        } else {
            swprintf_s(valBuf, L"%ls", s.errorText.empty() ? L"等待刷新" : s.errorText.c_str());
        }
        if (whiteBr && m_subFmt) {
            m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            dc->DrawTextW(valBuf, static_cast<UINT32>(wcslen(valBuf)), m_subFmt.Get(),
                          D2D1::RectF(rowR.left + 170.0f, y + 4.0f, rowR.right - rightBtnSpan - 8.0f, y + 22.0f),
                          s.ok ? whiteBr.Get() : subBr.Get());
            m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }

        if (isSub) {
            DrawActionPill(dc, D2D1::RectF(rowR.right - 52.0f, y + 4.0f, rowR.right - 28.0f, y + 22.0f),
                           L"+1", m_microFmt.Get(), D2D1::ColorF(0.039f, 0.518f, 1.0f, 0.24f), kIosCyan, alpha);
        }
        DrawActionPill(dc, D2D1::RectF(rowR.right - 24.0f, y + 4.0f, rowR.right - 6.0f, y + 22.0f),
                       m_iconFmt ? L"\uE74D" : L"×", m_iconFmt ? m_iconFmt.Get() : m_microFmt.Get(),
                       D2D1::ColorF(1, 1, 1, 0.08f), D2D1::ColorF(1, 1, 1, 0.60f), alpha);

        // 5px 柔滑渐变状态条（充裕冰蓝/翠绿、低余量琥珀、耗尽珊瑚红）
        const D2D1_RECT_F bar = D2D1::RectF(rowR.left + 12.0f, y + 30.0f, rowR.right - 12.0f, y + 35.0f);
        if (trackBr) dc->FillRoundedRectangle(D2D1::RoundedRect(bar, 2.5f, 2.5f), trackBr.Get());
        D2D1_COLOR_F colA = D2D1::ColorF(0.039f, 0.518f, 1.0f, alpha);
        D2D1_COLOR_F colB = D2D1::ColorF(0.188f, 0.820f, 0.345f, alpha);
        if (s.remainRatio < 0.20f) {
            colA = kIosRed; colB = D2D1::ColorF(1.0f, 0.45f, 0.38f, alpha);
        } else if (s.remainRatio < 0.45f) {
            colA = kIosOrange; colB = D2D1::ColorF(1.0f, 0.78f, 0.24f, alpha);
        }
        const float fw = std::max(5.0f, (bar.right - bar.left) * std::clamp(s.remainRatio, 0.0f, 1.0f));
        const D2D1_RECT_F fillR = D2D1::RectF(bar.left, bar.top, bar.left + fw, bar.bottom);
        D2D1_GRADIENT_STOP gStops[2]{ { 0.0f, colA }, { 1.0f, colB } };
        ComPtr<ID2D1GradientStopCollection> sc;
        ComPtr<ID2D1LinearGradientBrush> gBr;
        if (SUCCEEDED(dc->CreateGradientStopCollection(gStops, 2, &sc)) &&
            SUCCEEDED(dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(fillR.left, fillR.top), D2D1::Point2F(fillR.right, fillR.top)),
                sc.Get(), &gBr))) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(fillR, 2.5f, 2.5f), gBr.Get());
        }
        y += rowH + gap;
    }
}

void IslandWindow::DrawMailTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& body, float alpha) {
    using Microsoft::WRL::ComPtr;
    const D2D1_RECT_F addBtn = D2D1::RectF(body.right - 108.0f, body.top, body.right - 28.0f, body.top + 22.0f);
    const D2D1_RECT_F refreshBtn = D2D1::RectF(body.right - 22.0f, body.top, body.right, body.top + 22.0f);
    DrawActionPill(dc, addBtn, L"+ 绑定邮箱", m_microFmt.Get(),
                   D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.94f), D2D1::ColorF(0.039f, 0.039f, 0.047f, 1.0f), alpha);
    DrawActionPill(dc, refreshBtn, m_iconFmt ? L"\uE72C" : L"↻", m_iconFmt ? m_iconFmt.Get() : m_microFmt.Get(),
                   D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.09f), D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.85f), alpha);

    ComPtr<ID2D1SolidColorBrush> whiteBr, subBr, dotBr;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.96f, 0.96f, 0.97f, alpha), &whiteBr);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.62f * alpha), &subBr);
    dc->CreateSolidColorBrush(D2D1::ColorF(kIosBlue.r, kIosBlue.g, kIosBlue.b, alpha), &dotBr);

    const auto mails = m_ctx->Mail().UnreadHeaders();
    size_t unreadCnt = 0;
    for (const auto& m : mails) { if (m.isUnread) ++unreadCnt; }
    if (subBr && m_subFmt) {
        wchar_t hdr[64]{};
        swprintf_s(hdr, L"收件箱（%zu 封未读 / 共 %zu 封）", unreadCnt, mails.size());
        dc->DrawTextW(hdr, static_cast<UINT32>(wcslen(hdr)), m_subFmt.Get(),
                      D2D1::RectF(body.left + 2.0f, body.top, body.right - 116.0f, body.top + 22.0f), subBr.Get());
    }

    if (mails.empty()) {
        const std::wstring err = m_ctx->Mail().LastError();
        if (subBr && m_centerSubFmt) {
            const std::wstring msg = err.empty()
                ? L"支持 QQ / 163 / Gmail / Outlook / 自定义 IMAPS（DPAPI 加密）"
                : (L"邮箱提示：" + err);
            dc->DrawTextW(msg.c_str(), static_cast<UINT32>(msg.size()), m_centerSubFmt.Get(),
                          D2D1::RectF(body.left, body.top + 38.0f, body.right, body.top + 68.0f), subBr.Get());
        }
        const D2D1_RECT_F emptyBindBtn = D2D1::RectF((body.left + body.right) * 0.5f - 66.0f, body.top + 80.0f,
                                                     (body.left + body.right) * 0.5f + 66.0f, body.top + 108.0f);
        DrawActionPill(dc, emptyBindBtn, L"+ 绑定邮箱", m_microFmt.Get(),
                       D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f), D2D1::ColorF(0.039f, 0.039f, 0.047f, 1.0f), alpha);
        return;
    }

    constexpr int kVisibleRows = 3;
    const int maxScroll = std::max(0, static_cast<int>(mails.size()) - kVisibleRows);
    m_mailScroll = std::clamp(m_mailScroll, 0, maxScroll);

    const float rowH = 44.0f, gap = 6.0f;
    float y = body.top + 28.0f;
    for (int i = 0; i < kVisibleRows && (m_mailScroll + i) < static_cast<int>(mails.size()); ++i) {
        const auto& m = mails[static_cast<size_t>(m_mailScroll + i)];
        const D2D1_RECT_F rowR = D2D1::RectF(body.left, y, body.right, y + rowH);
        const std::wstring otp = ExtractOtpCode(m.subject);
        DrawBentoCard(dc, rowR, 14.0f, alpha, !otp.empty(), D2D1::ColorF(0.039f, 0.518f, 1.0f, 0.07f));

        float textLeft = rowR.left + 12.0f;
        if (m.isUnread && dotBr) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(rowR.left + 10.0f, y + 13.0f), 3.0f, 3.0f), dotBr.Get());
            textLeft = rowR.left + 18.0f;
        }
        const float rightLimit = !otp.empty() ? (rowR.right - 92.0f) : (m.isUnread ? (rowR.right - 56.0f) : (rowR.right - 12.0f));
        if (whiteBr && m_bodyFmt) {
            const std::wstring subj = FlattenOneLine(m.subject, 48);
            dc->DrawTextW(subj.c_str(), static_cast<UINT32>(subj.size()), m_bodyFmt.Get(),
                          D2D1::RectF(textLeft, y + 4.0f, rightLimit, y + 22.0f), m.isUnread ? whiteBr.Get() : subBr.Get());
        }
        if (subBr && m_subFmt) {
            std::wstring meta = FlattenOneLine(m.from, 20);
            if (!m.snippet.empty()) {
                meta += L" · " + FlattenOneLine(m.snippet, 30);
            } else {
                meta += L" · " + m.accountLabel;
            }
            dc->DrawTextW(meta.c_str(), static_cast<UINT32>(meta.size()), m_subFmt.Get(),
                          D2D1::RectF(textLeft, y + 23.0f, rightLimit, y + 40.0f), subBr.Get());
        }
        if (!otp.empty()) {
            DrawActionPill(dc, D2D1::RectF(rowR.right - 86.0f, y + 11.0f, rowR.right - 8.0f, y + rowH - 11.0f),
                           L"复制 " + otp, m_microFmt.Get(),
                           D2D1::ColorF(kIosGreen.r, kIosGreen.g, kIosGreen.b, 0.24f), kIosGreen, alpha);
        } else if (m.isUnread) {
            DrawActionPill(dc, D2D1::RectF(rowR.right - 50.0f, y + 11.0f, rowR.right - 8.0f, y + rowH - 11.0f),
                           L"已读", m_microFmt.Get(),
                           D2D1::ColorF(0.039f, 0.518f, 1.0f, 0.20f), kIosCyan, alpha);
        }
        y += rowH + gap;
    }
}

void IslandWindow::HandleMusicSeekDrag(float dipX) {
    if (!m_ctx) return;
    const auto& ms = m_ctx->Media().State();
    if (!ms.hasTimeline || ms.durationSec <= 0.1) return;
    const D2D1_RECT_F body = ContentBodyRect(CurrentCapsuleRectDip());
    const D2D1_RECT_F hit = MusicSeekBarHitRect(body);
    const float trackLeft = hit.left + 36.0f;
    const float trackRight = hit.right - 36.0f;
    const float pct = std::clamp((dipX - trackLeft) / std::max(1.0f, trackRight - trackLeft), 0.0f, 1.0f);
    m_ctx->Media().SeekToSeconds(static_cast<double>(pct) * ms.durationSec);
    m_dirty = true;
    m_ctx->RequestFrame();
}

void IslandWindow::HandleWheel(int delta) {
    if (m_state != IslandState::Expanded) return;
    const int step = (delta > 0) ? -1 : 1;
    if (m_activeTab == Tab::Clipboard) m_clipScroll = std::max(0, m_clipScroll + step);
    else if (m_activeTab == Tab::Notes) m_noteScroll = std::max(0, m_noteScroll + step);
    else if (m_activeTab == Tab::AiQuota) m_aiScroll = std::max(0, m_aiScroll + step);
    else if (m_activeTab == Tab::Mail) m_mailScroll = std::max(0, m_mailScroll + step);
    m_dirty = true;
    if (m_ctx) m_ctx->RequestFrame();
}

void IslandWindow::HandleClick(float dipX, float dipY) {
    if (!m_ctx) return;
    if (m_state != IslandState::Expanded) {
        EnterExpandedState(true);
        return;
    }

    const D2D1_RECT_F card = CurrentCapsuleRectDip();

    // 1. 图钉锁定按钮
    if (PtInRectF(PinBtnRect(card), dipX, dipY)) {
        m_pinned = !m_pinned;
        m_ctx->ConfigMgr().Config().islandPinned = m_pinned;
        m_ctx->ConfigMgr().Save();
        m_dirty = true;
        m_ctx->RequestFrame();
        return;
    }

    // 2. 顶部 Segmented Tab 切换
    for (int i = 0; i < kTabCount; ++i) {
        if (PtInRectF(TabRect(card, i), dipX, dipY)) {
            SwitchTab(static_cast<Tab>(i));
            return;
        }
    }

    const D2D1_RECT_F body = ContentBodyRect(card);

    // 3. 各标签页交互
    if (m_activeTab == Tab::Overview) {
        const float gap = 8.0f;
        const float midX = (body.left + body.right) * 0.5f;
        const float midY = body.top + (body.bottom - body.top) * 0.50f;
        const D2D1_RECT_F bl = D2D1::RectF(body.left, midY + gap * 0.5f, midX - gap * 0.5f, body.bottom);
        const D2D1_RECT_F br = D2D1::RectF(midX + gap * 0.5f, midY + gap * 0.5f, body.right, body.bottom);

        const D2D1_RECT_F focusToggleBtn = D2D1::RectF(bl.right - 88.0f, bl.bottom - 30.0f, bl.right - 44.0f, bl.bottom - 10.0f);
        const D2D1_RECT_F focusResetBtn = D2D1::RectF(bl.right - 40.0f, bl.bottom - 30.0f, bl.right - 10.0f, bl.bottom - 10.0f);
        if (PtInRectF(focusToggleBtn, dipX, dipY)) {
            m_focusRunning = !m_focusRunning;
            if (m_focusRunning) SetTimer(m_renderHwnd, kTimerFocusTick, 1000, nullptr);
            else KillTimer(m_renderHwnd, kTimerFocusTick);
            m_dirty = true;
            m_ctx->RequestFrame();
            return;
        }
        if (PtInRectF(focusResetBtn, dipX, dipY)) {
            m_focusRunning = false;
            m_focusBreakMode = false;
            m_focusRemainSec = 25 * 60;
            KillTimer(m_renderHwnd, kTimerFocusTick);
            m_dirty = true;
            m_ctx->RequestFrame();
            return;
        }

        const D2D1_RECT_F sipAddBtn = D2D1::RectF(br.left + 12.0f, br.bottom - 30.0f, br.left + 86.0f, br.bottom - 10.0f);
        const D2D1_RECT_F sipUndoBtn = D2D1::RectF(br.right - 46.0f, br.bottom - 30.0f, br.right - 12.0f, br.bottom - 10.0f);
        if (PtInRectF(sipAddBtn, dipX, dipY)) {
            m_hydration.AddSip();
            m_dirty = true;
            m_ctx->RequestFrame();
            return;
        }
        if (PtInRectF(sipUndoBtn, dipX, dipY)) {
            m_hydration.UndoSip();
            m_dirty = true;
            m_ctx->RequestFrame();
            return;
        }
    } else if (m_activeTab == Tab::Music) {
        if (PtInRectF(MusicPrevBtnRect(body), dipX, dipY)) { m_ctx->Media().TrySkipPrevious(); return; }
        if (PtInRectF(MusicPlayBtnRect(body), dipX, dipY)) { m_ctx->Media().TryTogglePlayPause(); return; }
        if (PtInRectF(MusicNextBtnRect(body), dipX, dipY)) { m_ctx->Media().TrySkipNext(); return; }
        if (PtInRectF(MusicSeekBarHitRect(body), dipX, dipY)) { HandleMusicSeekDrag(dipX); return; }
    } else if (m_activeTab == Tab::Clipboard) {
        const D2D1_RECT_F pauseBtn = D2D1::RectF(body.right - 108.0f, body.top, body.right - 50.0f, body.top + 20.0f);
        const D2D1_RECT_F clearBtn = D2D1::RectF(body.right - 44.0f, body.top, body.right, body.top + 20.0f);
        if (PtInRectF(pauseBtn, dipX, dipY)) {
            m_clipboard.SetPaused(!m_clipboard.IsPaused());
            m_dirty = true;
            m_ctx->RequestFrame();
            return;
        }
        if (PtInRectF(clearBtn, dipX, dipY)) {
            m_clipboard.ClearAll();
            m_clipScroll = 0;
            m_dirty = true;
            m_ctx->RequestFrame();
            return;
        }
        const auto& items = m_clipboard.Items();
        float y = body.top + 26.0f;
        for (int i = 0; i < 4 && (m_clipScroll + i) < static_cast<int>(items.size()); ++i) {
            const size_t idx = static_cast<size_t>(m_clipScroll + i);
            const D2D1_RECT_F rowR = D2D1::RectF(body.left, y, body.right, y + 31.0f);
            const D2D1_RECT_F delR = D2D1::RectF(rowR.right - 26.0f, y + 6.0f, rowR.right - 6.0f, y + 25.0f);
            if (PtInRectF(delR, dipX, dipY)) {
                m_clipboard.DeleteItem(idx);
                m_dirty = true;
                m_ctx->RequestFrame();
                return;
            }
            if (PtInRectF(rowR, dipX, dipY)) {
                const std::wstring otp = ExtractOtpCode(items[idx]);
                if (!otp.empty()) {
                    CopyTextToClipboard(m_renderHwnd, otp);
                    ShowToast(L"验证码 " + otp + L" 已复制");
                } else {
                    m_clipboard.CopyItemToSystem(idx);
                    ShowToast(L"已复制到剪贴板");
                }
                return;
            }
            y += 36.0f;
        }
    } else if (m_activeTab == Tab::Notes) {
        const D2D1_RECT_F addBtn = D2D1::RectF(body.right - 116.0f, body.top, body.right, body.top + 20.0f);
        if (PtInRectF(addBtn, dipX, dipY)) {
            const std::wstring txt = FlattenOneLine(ReadClipboardText(m_renderHwnd), 80);
            if (!txt.empty()) {
                m_notes.AddNote(txt);
                m_noteScroll = 0;
                m_dirty = true;
                m_ctx->RequestFrame();
            }
            return;
        }
        const auto& items = m_notes.Items();
        float y = body.top + 26.0f;
        for (int i = 0; i < 4 && (m_noteScroll + i) < static_cast<int>(items.size()); ++i) {
            const size_t idx = static_cast<size_t>(m_noteScroll + i);
            const D2D1_RECT_F rowR = D2D1::RectF(body.left, y, body.right, y + 31.0f);
            const D2D1_RECT_F delR = D2D1::RectF(rowR.right - 26.0f, y + 6.0f, rowR.right - 6.0f, y + 25.0f);
            if (PtInRectF(delR, dipX, dipY)) {
                m_notes.DeleteNote(idx);
                m_dirty = true;
                m_ctx->RequestFrame();
                return;
            }
            if (PtInRectF(rowR, dipX, dipY)) {
                m_notes.ToggleDone(idx);
                m_dirty = true;
                m_ctx->RequestFrame();
                return;
            }
            y += 36.0f;
        }
    } else if (m_activeTab == Tab::AiQuota) {
        const D2D1_RECT_F addBtn = D2D1::RectF(body.right - 108.0f, body.top, body.right - 28.0f, body.top + 22.0f);
        const D2D1_RECT_F refreshBtn = D2D1::RectF(body.right - 22.0f, body.top, body.right, body.top + 22.0f);
        const auto snaps = m_ctx->Quota().Snapshots();
        const D2D1_RECT_F emptyAddBtn = D2D1::RectF((body.left + body.right) * 0.5f - 66.0f, body.top + 80.0f,
                                                    (body.left + body.right) * 0.5f + 66.0f, body.top + 108.0f);
        if (PtInRectF(addBtn, dipX, dipY) || (snaps.empty() && PtInRectF(emptyAddBtn, dipX, dipY))) {
            if (ShowAddAiAccountDialog(m_renderHwnd, *m_ctx)) {
                m_dirty = true;
                m_ctx->RequestFrame();
            }
            return;
        }
        if (PtInRectF(refreshBtn, dipX, dipY)) {
            m_ctx->Quota().RefreshNow();
            ShowToast(L"正在刷新 AI 额度");
            return;
        }
        float y = body.top + 28.0f;
        for (int i = 0; i < 3 && (m_aiScroll + i) < static_cast<int>(snaps.size()); ++i) {
            const auto& s = snaps[static_cast<size_t>(m_aiScroll + i)];
            const D2D1_RECT_F rowR = D2D1::RectF(body.left, y, body.right, y + 44.0f);
            const D2D1_RECT_F delBtn = D2D1::RectF(rowR.right - 24.0f, y + 4.0f, rowR.right - 6.0f, y + 22.0f);
            const D2D1_RECT_F incBtn = D2D1::RectF(rowR.right - 52.0f, y + 4.0f, rowR.right - 28.0f, y + 22.0f);
            if (PtInRectF(delBtn, dipX, dipY)) {
                auto& accs = m_ctx->ConfigMgr().Config().aiAccounts;
                accs.erase(std::remove_if(accs.begin(), accs.end(), [&](const AiAccountConfig& a) { return a.id == s.accountId; }), accs.end());
                m_ctx->Secrets().RemoveSecret(s.accountId);
                m_ctx->Secrets().Save();
                m_ctx->ConfigMgr().Save();
                m_ctx->Quota().ReloadConfig();
                m_dirty = true;
                m_ctx->RequestFrame();
                return;
            }
            if (s.mode == 3 && PtInRectF(incBtn, dipX, dipY)) {
                for (auto& a : m_ctx->ConfigMgr().Config().aiAccounts) {
                    if (a.id == s.accountId) {
                        a.subUsedCount = std::min(a.subLimitCount, a.subUsedCount + 1);
                        break;
                    }
                }
                m_ctx->ConfigMgr().Save();
                m_ctx->Quota().RefreshNow();
                m_dirty = true;
                m_ctx->RequestFrame();
                return;
            }
            y += 50.0f;
        }
    } else if (m_activeTab == Tab::Mail) {
        const D2D1_RECT_F addBtn = D2D1::RectF(body.right - 108.0f, body.top, body.right - 28.0f, body.top + 22.0f);
        const D2D1_RECT_F refreshBtn = D2D1::RectF(body.right - 22.0f, body.top, body.right, body.top + 22.0f);
        const auto mails = m_ctx->Mail().UnreadHeaders();
        const D2D1_RECT_F emptyBindBtn = D2D1::RectF((body.left + body.right) * 0.5f - 66.0f, body.top + 80.0f,
                                                     (body.left + body.right) * 0.5f + 66.0f, body.top + 108.0f);
        if (PtInRectF(addBtn, dipX, dipY) || (mails.empty() && PtInRectF(emptyBindBtn, dipX, dipY))) {
            if (ShowAddMailAccountDialog(m_renderHwnd, *m_ctx)) {
                m_dirty = true;
                m_ctx->RequestFrame();
            }
            return;
        }
        if (PtInRectF(refreshBtn, dipX, dipY)) {
            m_ctx->Mail().RefreshNow();
            ShowToast(L"正在检查新邮件");
            return;
        }
        float y = body.top + 28.0f;
        for (int i = 0; i < 3 && (m_mailScroll + i) < static_cast<int>(mails.size()); ++i) {
            const auto& m = mails[static_cast<size_t>(m_mailScroll + i)];
            const D2D1_RECT_F rowR = D2D1::RectF(body.left, y, body.right, y + 44.0f);
            const std::wstring otp = ExtractOtpCode(m.subject);
            const D2D1_RECT_F otpBtn = D2D1::RectF(rowR.right - 86.0f, y + 11.0f, rowR.right - 8.0f, y + 33.0f);
            const D2D1_RECT_F readBtn = D2D1::RectF(rowR.right - 50.0f, y + 11.0f, rowR.right - 8.0f, y + 33.0f);
            if (!otp.empty() && PtInRectF(otpBtn, dipX, dipY)) {
                CopyTextToClipboard(m_renderHwnd, otp);
                ShowToast(L"验证码 " + otp + L" 已复制");
                return;
            }
            if (otp.empty() && m.isUnread && PtInRectF(readBtn, dipX, dipY)) {
                m_ctx->Mail().MarkAsReadAsync(m.accountId, m.uid);
                ShowToast(L"已标记为已读");
                return;
            }
            if (PtInRectF(rowR, dipX, dipY) && !m.webmailUrl.empty()) {
                std::wstring url = m.webmailUrl;
                std::thread([u = std::move(url)]() {
                    ShellExecuteW(nullptr, L"open", u.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                }).detach();
                return;
            }
            y += 50.0f;
        }
    }
}

LRESULT CALLBACK IslandWindow::RenderWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    IslandWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<IslandWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->m_renderHwnd = hwnd;
    } else {
        self = reinterpret_cast<IslandWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleRenderMessage(msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK IslandWindow::HitWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    IslandWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<IslandWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->m_hitHwnd = hwnd;
    } else {
        self = reinterpret_cast<IslandWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleHitMessage(msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT IslandWindow::HandleHitMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    auto clientToRenderDip = [&](LPARAM lp, float& outDipX, float& outDipY) {
        POINT sp{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ClientToScreen(m_hitHwnd, &sp);
        const float totalScale = m_dpiScale * EffectiveScale();
        outDipX = (static_cast<float>(sp.x) - static_cast<float>(m_overlayX)) / totalScale;
        outDipY = (static_cast<float>(sp.y) - static_cast<float>(m_overlayY)) / totalScale;
    };

    switch (msg) {
    case WM_NCHITTEST:
        return HTCLIENT;

    case WM_ERASEBKGND: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        RECT rc{};
        GetClientRect(m_hitHwnd, &rc);
        FillRect(hdc, &rc, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        return 1;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(m_hitHwnd, &ps);
        FillRect(hdc, &ps.rcPaint, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        EndPaint(m_hitHwnd, &ps);
        return 0;
    }

    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_MOUSEWHEEL: {
        HandleWheel(GET_WHEEL_DELTA_WPARAM(wParam));
        return 0;
    }

    case WM_MOUSEMOVE: {
        if (IsAltPassThroughActive()) {
            m_altPassThrough = true;
            m_altAlpha.target = 0.30f;
            SetHitWindowPassThrough(true);
            SetTimer(m_renderHwnd, kTimerAltPoll, 32, nullptr);
            m_dirty = true;
            if (m_ctx) m_ctx->RequestFrame();
            return 0;
        }

        clientToRenderDip(lParam, m_mouseDipX, m_mouseDipY);
        MarkCursorActivity();

        if (!m_trackingMouse) {
            ClickAuditLog::Instance().Log("HIT", "IslandHit WM_MOUSEMOVE enter dip=(%.1f,%.1f) state=%d",
                                          m_mouseDipX, m_mouseDipY, static_cast<int>(m_state));
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = m_hitHwnd;
            TrackMouseEvent(&tme);
            m_trackingMouse = true;
        }

        const bool inCap = IsPointInCurrentCapsule(m_mouseDipX, m_mouseDipY);
        m_cursorInsideCapsule = inCap;

        if (m_draggingSeek) {
            HandleMusicSeekDrag(m_mouseDipX);
            return 0;
        }

        if (inCap) {
            if (m_hoverOutGraceArmed) {
                KillTimer(m_renderHwnd, kTimerHoverOutGrace);
                m_hoverOutGraceArmed = false;
            }
            if (m_state != IslandState::Expanded && !m_hoverExpandArmed) {
                SetTimer(m_renderHwnd, kTimerHoverExpand, kHoverExpandDelayMs, nullptr);
                m_hoverExpandArmed = true;
            }
        } else {
            if (m_hoverExpandArmed) {
                KillTimer(m_renderHwnd, kTimerHoverExpand);
                m_hoverExpandArmed = false;
            }
            if (m_state == IslandState::Expanded && !m_pinned && !m_hoverOutGraceArmed) {
                SetTimer(m_renderHwnd, kTimerHoverOutGrace, kHoverOutGraceMs, nullptr);
                m_hoverOutGraceArmed = true;
            }
        }

        if (m_state == IslandState::Expanded) {
            const D2D1_RECT_F card = CurrentCapsuleRectDip();
            int newHovTab = -1;
            for (int i = 0; i < kTabCount; ++i) {
                if (PtInRectF(TabRect(card, i), m_mouseDipX, m_mouseDipY)) {
                    newHovTab = i;
                    break;
                }
            }
            if (newHovTab != m_hoveredTab) {
                m_hoveredTab = newHovTab;
                m_dirty = true;
                if (m_ctx) m_ctx->RequestFrame();
            }
        }

        if (m_state == IslandState::Expanded && m_activeTab == Tab::Music) {
            const D2D1_RECT_F body = ContentBodyRect(CurrentCapsuleRectDip());
            const bool seekHov = PtInRectF(MusicSeekBarHitRect(body), m_mouseDipX, m_mouseDipY);
            if (seekHov != m_seekHovered) {
                m_seekHovered = seekHov;
                m_seekThickness.target = (seekHov || m_draggingSeek) ? 7.2f : 5.0f;
            }
            int newHovBtn = -1;
            if (PtInRectF(MusicPrevBtnRect(body), m_mouseDipX, m_mouseDipY)) newHovBtn = 0;
            else if (PtInRectF(MusicPlayBtnRect(body), m_mouseDipX, m_mouseDipY)) newHovBtn = 1;
            else if (PtInRectF(MusicNextBtnRect(body), m_mouseDipX, m_mouseDipY)) newHovBtn = 2;
            if (newHovBtn != m_hoveredButton) {
                m_hoveredButton = newHovBtn;
                for (int i = 0; i < 3; ++i) {
                    m_btnScale[i].target = (m_pressedButton == i) ? 0.88f : ((m_hoveredButton == i) ? 1.07f : 1.0f);
                }
            }
        }

        UpdatePetGazeFromGlobalCursor();
        m_dirty = true;
        if (m_ctx) m_ctx->RequestFrame();
        return 0;
    }

    case WM_MOUSELEAVE: {
        m_trackingMouse = false;
        m_cursorInsideCapsule = false;
        m_mouseDipX = -1000.0f;
        m_mouseDipY = -1000.0f;
        m_petHovered = false;
        m_petSmile.target = 0.0f;
        m_petTilt.target = 0.0f;
        m_hoveredButton = -1;
        m_seekHovered = false;
        if (!m_draggingSeek) m_seekThickness.target = 5.0f;
        for (int i = 0; i < 3; ++i) m_btnScale[i].target = 1.0f;

        if (m_hoverExpandArmed) {
            KillTimer(m_renderHwnd, kTimerHoverExpand);
            m_hoverExpandArmed = false;
        }
        if (m_state == IslandState::Expanded && !m_pinned && !m_draggingSeek && !m_hoverOutGraceArmed) {
            SetTimer(m_renderHwnd, kTimerHoverOutGrace, kHoverOutGraceMs, nullptr);
            m_hoverOutGraceArmed = true;
        }
        m_dirty = true;
        if (m_ctx) m_ctx->RequestFrame();
        return 0;
    }

    case WM_LBUTTONDOWN: {
        float dipX = 0.0f, dipY = 0.0f;
        clientToRenderDip(lParam, dipX, dipY);
        ClickAuditLog::Instance().Log("HIT", "IslandHit WM_LBUTTONDOWN dip=(%.1f,%.1f) state=%d tab=%d cap=0x%p",
                                      dipX, dipY, static_cast<int>(m_state), static_cast<int>(m_activeTab),
                                      static_cast<void*>(GetCapture()));
        MarkCursorActivity();

        if (m_state == IslandState::Expanded) {
            const D2D1_RECT_F card = CurrentCapsuleRectDip();
            int newHovTab = -1;
            for (int i = 0; i < kTabCount; ++i) {
                if (PtInRectF(TabRect(card, i), m_mouseDipX, m_mouseDipY)) {
                    newHovTab = i;
                    break;
                }
            }
            if (newHovTab != m_hoveredTab) {
                m_hoveredTab = newHovTab;
                m_dirty = true;
                if (m_ctx) m_ctx->RequestFrame();
            }
        }

        if (m_state == IslandState::Expanded && m_activeTab == Tab::Music) {
            const D2D1_RECT_F body = ContentBodyRect(CurrentCapsuleRectDip());
            if (PtInRectF(MusicSeekBarHitRect(body), dipX, dipY)) {
                m_draggingSeek = true;
                m_seekThickness.target = 7.5f;
                SetCapture(m_hitHwnd);
                HandleMusicSeekDrag(dipX);
                return 0;
            }
            if (PtInRectF(MusicPrevBtnRect(body), dipX, dipY)) m_pressedButton = 0;
            else if (PtInRectF(MusicPlayBtnRect(body), dipX, dipY)) m_pressedButton = 1;
            else if (PtInRectF(MusicNextBtnRect(body), dipX, dipY)) m_pressedButton = 2;
            if (m_pressedButton >= 0) {
                m_btnScale[m_pressedButton].target = 0.88f;
                m_dirty = true;
                if (m_ctx) m_ctx->RequestFrame();
                return 0;
            }
        }
        HandleClick(dipX, dipY);
        return 0;
    }

    case WM_LBUTTONUP: {
        float dipX = 0.0f, dipY = 0.0f;
        clientToRenderDip(lParam, dipX, dipY);
        MarkCursorActivity();

        if (GetCapture() == m_hitHwnd) {
            ReleaseCapture();
        }
        if (m_draggingSeek) {
            m_draggingSeek = false;
            m_seekThickness.target = m_seekHovered ? 7.2f : 5.0f;
            if (!IsPointInCurrentCapsule(dipX, dipY) && !m_pinned && !m_hoverOutGraceArmed) {
                SetTimer(m_renderHwnd, kTimerHoverOutGrace, kHoverOutGraceMs, nullptr);
                m_hoverOutGraceArmed = true;
            }
            m_dirty = true;
            if (m_ctx) m_ctx->RequestFrame();
            return 0;
        }
        if (m_pressedButton >= 0) {
            const int pressed = m_pressedButton;
            m_pressedButton = -1;
            m_btnScale[pressed].target = (m_hoveredButton == pressed) ? 1.07f : 1.0f;
            HandleClick(dipX, dipY);
            m_dirty = true;
            if (m_ctx) m_ctx->RequestFrame();
            return 0;
        }
        return 0;
    }

    case WM_RBUTTONUP:
    case WM_CANCELMODE:
    case WM_KILLFOCUS:
    case WM_CAPTURECHANGED:
        if (GetCapture() == m_hitHwnd) {
            ReleaseCapture();
        }
        m_draggingSeek = false;
        m_pressedButton = -1;
        return 0;

    default:
        break;
    }
    return DefWindowProcW(m_hitHwnd, msg, wParam, lParam);
}

LRESULT IslandWindow::HandleRenderMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_NCHITTEST:
        return HTTRANSPARENT;

    case WM_CLIPBOARDUPDATE: {
        // 严禁在 UI 主线程同步 OpenClipboard / 读大图 / 写盘：仅发 150ms 防抖信号交给后台线程
        if (!m_clipboard.ShouldIgnoreUpdate() && m_renderHwnd) {
            SetTimer(m_renderHwnd, kTimerClipboardDebounce, 150, nullptr);
        }
        return 0;
    }

    case kMsgClipboardTextReady: {
        std::unique_ptr<std::wstring> txt(reinterpret_cast<std::wstring*>(lParam));
        if (txt && m_clipboard.AddTextItemAsync(std::move(*txt))) {
            const auto& items = m_clipboard.Items();
            if (!items.empty()) {
                const std::wstring otp = ExtractOtpCode(items.front());
                if (!otp.empty()) {
                    ShowToast(L"已识别验证码 " + otp, 3000);
                }
            }
            m_dirty = true;
            if (m_ctx) m_ctx->RequestFrame();
        }
        return 0;
    }

    case WM_INPUT: {
        const bool altNow = IsAltPassThroughActive();
        if (altNow != m_altPassThrough) {
            m_altPassThrough = altNow;
            m_altAlpha.target = altNow ? 0.30f : 1.0f;
            SetHitWindowPassThrough(altNow);
            if (altNow) SetTimer(m_renderHwnd, kTimerAltPoll, 32, nullptr);
            else KillTimer(m_renderHwnd, kTimerAltPoll);
            m_dirty = true;
            if (m_ctx) m_ctx->RequestFrame();
        }
        if (m_petEnabled && !m_fullscreenHidden) {
            MarkCursorActivity();
            UpdatePetGazeFromGlobalCursor();
            if (m_ctx && (!IsSpringSettled(m_petLookX) || !IsSpringSettled(m_petLookY))) {
                m_ctx->RequestFrame();
            }
        }
        return 0;
    }

    case WM_POWERBROADCAST:
        if (wParam == PBT_APMPOWERSTATUSCHANGE) {
            RefreshPowerStatus();
            UpdateTargetState();
            m_dirty = true;
            if (m_ctx) m_ctx->RequestFrame();
        }
        return TRUE;

    case WM_TIMER: {
        switch (wParam) {
        case kTimerHoverExpand:
            KillTimer(m_renderHwnd, kTimerHoverExpand);
            m_hoverExpandArmed = false;
            if (m_cursorInsideCapsule && !m_fullscreenHidden && !IsAltPassThroughActive()) {
                EnterExpandedState(true);
            }
            return 0;

        case kTimerHoverOutGrace:
            KillTimer(m_renderHwnd, kTimerHoverOutGrace);
            m_hoverOutGraceArmed = false;
            if (!m_cursorInsideCapsule && !m_draggingSeek && !m_pinned) {
                RequestCollapseState();
            }
            return 0;

        case kTimerMinuteClock:
            RefreshCompactClockText();
            RefreshPowerStatus();
            ScheduleMinuteClockTimer();
            UpdateTargetState();
            m_dirty = true;
            if (m_ctx) m_ctx->RequestFrame();
            return 0;

        case kTimerPetBlink: {
            KillTimer(m_renderHwnd, kTimerPetBlink);
            if (m_petEnabled && !m_fullscreenHidden) {
                static thread_local std::mt19937 rng{ std::random_device{}() };
                std::uniform_int_distribution<int> dblDist(0, 99);
                m_petBlinking = true;
                m_petBlinkElapsed = 0.0f;
                m_petDoubleBlinkPending = (dblDist(rng) < 20);
                m_dirty = true;
                if (m_ctx) m_ctx->RequestFrame();
            }
            return 0;
        }

        case kTimerDoubleBlink:
            KillTimer(m_renderHwnd, kTimerDoubleBlink);
            if (m_petEnabled && !m_fullscreenHidden) {
                m_petBlinking = true;
                m_petBlinkElapsed = 0.0f;
                m_dirty = true;
                if (m_ctx) m_ctx->RequestFrame();
            }
            return 0;

        case kTimerIdleSuspend:
            KillTimer(m_renderHwnd, kTimerIdleSuspend);
            return 0;

        case kTimerAltPoll:
            if (!IsAltPassThroughActive()) {
                KillTimer(m_renderHwnd, kTimerAltPoll);
                m_altPassThrough = false;
                m_altAlpha.target = 1.0f;
                SetHitWindowPassThrough(false);
                m_dirty = true;
                if (m_ctx) m_ctx->RequestFrame();
            }
            return 0;

        case kTimerSysPerf:
            SampleSystemPerformance();
            m_dirty = true;
            if (m_ctx) m_ctx->RequestFrame();
            return 0;

        case kTimerFocusTick:
            if (m_focusRunning) {
                if (m_focusRemainSec > 0) {
                    --m_focusRemainSec;
                } else {
                    m_focusBreakMode = !m_focusBreakMode;
                    m_focusRemainSec = m_focusBreakMode ? (5 * 60) : (25 * 60);
                    ShowToast(m_focusBreakMode ? L"专注完成，休息 5 分钟" : L"休息结束，开始新一轮专注", 3500);
                }
                m_dirty = true;
                if (m_ctx) m_ctx->RequestFrame();
            }
            return 0;

        case kTimerToastClear:
            KillTimer(m_renderHwnd, kTimerToastClear);
            m_toastText.clear();
            UpdateTargetState();
            m_dirty = true;
            if (m_ctx) m_ctx->RequestFrame();
            return 0;

        case kTimerClipboardDebounce: {
            KillTimer(m_renderHwnd, kTimerClipboardDebounce);
            HWND targetHwnd = m_renderHwnd;
            // 在后台线程检查并仅读取纯文本（自动忽略截图大图，0ms 阻塞 UI 线程）
            std::thread([targetHwnd]() {
                if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) {
                    return;
                }
                if (!OpenClipboard(nullptr)) {
                    return;
                }
                std::wstring text;
                HANDLE hData = GetClipboardData(CF_UNICODETEXT);
                if (hData) {
                    const wchar_t* ptr = static_cast<const wchar_t*>(GlobalLock(hData));
                    if (ptr) {
                        size_t len = wcsnlen(ptr, 4096);
                        text.assign(ptr, len);
                        GlobalUnlock(hData);
                    }
                }
                CloseClipboard();
                if (!text.empty() && targetHwnd && IsWindow(targetHwnd)) {
                    auto* p = new std::wstring(std::move(text));
                    if (!PostMessageW(targetHwnd, kMsgClipboardTextReady, 0, reinterpret_cast<LPARAM>(p))) {
                        delete p;
                    }
                }
            }).detach();
            return 0;
        }

        case kTimerExpandGuard: {
            if (m_state != IslandState::Expanded || m_fullscreenHidden) {
                KillTimer(m_renderHwnd, kTimerExpandGuard);
                m_expandOutsideSinceMs = 0;
                return 0;
            }
            if (m_pinned || m_draggingSeek) {
                m_expandOutsideSinceMs = 0;
                return 0;
            }
            POINT pt{};
            if (GetCursorPos(&pt)) {
                const D2D1_RECT_F cap = CurrentCapsuleRectDip();
                const float totalScale = m_dpiScale * EffectiveScale();
                RECT capScreen{};
                capScreen.left = m_overlayX + static_cast<LONG>(std::floor(cap.left * totalScale));
                capScreen.top = m_overlayY + static_cast<LONG>(std::floor(cap.top * totalScale));
                capScreen.right = m_overlayX + static_cast<LONG>(std::ceil(cap.right * totalScale));
                capScreen.bottom = m_overlayY + static_cast<LONG>(std::ceil(cap.bottom * totalScale));
                if (PtInRect(&capScreen, pt)) {
                    m_expandOutsideSinceMs = 0;
                } else {
                    const ULONGLONG now = GetTickCount64();
                    if (m_expandOutsideSinceMs == 0) {
                        m_expandOutsideSinceMs = now;
                    } else if (now - m_expandOutsideSinceMs >= 300) {
                        ClickAuditLog::Instance().Log(
                            "IslandGuard",
                            "cursor outside >=300ms pt=(%ld,%ld) cap=(%ld,%ld,%ld,%ld) -> force collapse",
                            pt.x, pt.y, capScreen.left, capScreen.top, capScreen.right, capScreen.bottom);
                        RequestCollapseState();
                    }
                }
            }
            return 0;
        }

        default:
            break;
        }
        return 0;
    }

    case WM_DPICHANGED:
        RefreshDisplayGeometry();
        if (m_ctx) m_ctx->RequestFrame();
        return 0;

    default:
        break;
    }
    return DefWindowProcW(m_renderHwnd, msg, wParam, lParam);
}

} // namespace lg
