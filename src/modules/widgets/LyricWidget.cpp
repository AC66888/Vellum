#include "modules/widgets/LyricWidget.h"
#include "core/AppContext.h"
#include "core/MediaService.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>

namespace lg {

namespace {

constexpr wchar_t kLyricStageClass[] = L"LiquidGlassFullscreenLyrics";

float ApproachExp(float current, float target, float speed, float dt) {
    float k = 1.0f - std::exp(-speed * dt);
    float next = current + (target - current) * k;
    if (std::abs(target - next) < 0.0012f) {
        return target;
    }
    return next;
}

D2D1_COLOR_F ApproachColor(const D2D1_COLOR_F& c, const D2D1_COLOR_F& t, float speed, float dt) {
    return D2D1::ColorF(
        ApproachExp(c.r, t.r, speed, dt),
        ApproachExp(c.g, t.g, speed, dt),
        ApproachExp(c.b, t.b, speed, dt),
        ApproachExp(c.a, t.a, speed, dt));
}

float EaseOutQuart(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    float u = 1.0f - t;
    return 1.0f - u * u * u * u;
}

float EaseOutExpo(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return (t >= 1.0f) ? 1.0f : (1.0f - std::pow(2.0f, -9.0f * t));
}

D2D1_COLOR_F HsvToRgb(float hDeg, float s, float v, float a = 1.0f) {
    float h = std::fmod(hDeg, 360.0f);
    if (h < 0.0f) h += 360.0f;
    float c = v * s;
    float x = c * (1.0f - std::abs(std::fmod(h / 60.0f, 2.0f) - 1.0f));
    float m = v - c;
    float r = 0.0f, g = 0.0f, b = 0.0f;
    if (h < 60.0f)       { r = c; g = x; b = 0; }
    else if (h < 120.0f) { r = x; g = c; b = 0; }
    else if (h < 180.0f) { r = 0; g = c; b = x; }
    else if (h < 240.0f) { r = 0; g = x; b = c; }
    else if (h < 300.0f) { r = x; g = 0; b = c; }
    else                 { r = c; g = 0; b = x; }
    return D2D1::ColorF(r + m, g + m, b + m, a);
}

void RgbToHsv(const D2D1_COLOR_F& col, float& outH, float& outS, float& outV) {
    float maxC = std::max({ col.r, col.g, col.b });
    float minC = std::min({ col.r, col.g, col.b });
    float d = maxC - minC;
    outV = maxC;
    outS = (maxC > 0.001f) ? (d / maxC) : 0.0f;
    if (d < 0.001f) {
        outH = 0.0f;
    } else if (maxC == col.r) {
        outH = 60.0f * std::fmod((col.g - col.b) / d, 6.0f);
    } else if (maxC == col.g) {
        outH = 60.0f * (((col.b - col.r) / d) + 2.0f);
    } else {
        outH = 60.0f * (((col.r - col.g) / d) + 4.0f);
    }
    if (outH < 0.0f) outH += 360.0f;
}

bool IsSoftPunct(wchar_t ch) {
    return ch == L' ' || ch == L'　' || ch == L',' || ch == L'，' || ch == L'、' ||
           ch == L'。' || ch == L'；' || ch == L';' || ch == L'!' || ch == L'！' ||
           ch == L'?' || ch == L'？';
}

bool IsAsciiAlphaNum(wchar_t ch) {
    return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') ||
           (ch >= L'0' && ch <= L'9') || ch == L'\'' || ch == L'-';
}

// 将句子切分为视觉原子单元：中文逐字，英文按词（保证英文单词不被拆碎，中文每个字都有独立大小韵律）
std::vector<std::wstring> TokenizeForRhythm(const std::wstring& line) {
    std::vector<std::wstring> tokens;
    std::wstring word;
    auto flushWord = [&]() {
        if (!word.empty()) {
            tokens.push_back(std::move(word));
            word.clear();
        }
    };
    for (wchar_t ch : line) {
        if (IsAsciiAlphaNum(ch)) {
            word.push_back(ch);
        } else {
            flushWord();
            if (ch == L' ' || ch == L'　') {
                // 保留适度空格停顿（若前一个已是空格则忽略）
                if (!tokens.empty() && tokens.back() != L" ") {
                    tokens.push_back(L" ");
                }
            } else if (!IsSoftPunct(ch)) {
                tokens.push_back(std::wstring(1, ch));
            } else if (!tokens.empty() && tokens.back() != L" ") {
                tokens.push_back(L" ");
            }
        }
    }
    flushWord();
    while (!tokens.empty() && tokens.front() == L" ") tokens.erase(tokens.begin());
    while (!tokens.empty() && tokens.back() == L" ") tokens.pop_back();
    return tokens;
}

} // namespace

LyricWidget::LyricWidget() = default;

LyricWidget::~LyricWidget() {
    Destroy();
}

bool LyricWidget::Create(AppContext& ctx) {
    Destroy();
    m_ctx = &ctx;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &LyricWidget::WndProc;
    wc.hInstance = ctx.Instance();
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kLyricStageClass;
    RegisterClassExW(&wc);

    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);
    const int monX = static_cast<int>(mi.rcMonitor.left);
    const int monY = static_cast<int>(mi.rcMonitor.top);
    const int monW = std::max(1, static_cast<int>(mi.rcMonitor.right - mi.rcMonitor.left));
    const int monH = std::max(1, static_cast<int>(mi.rcMonitor.bottom - mi.rcMonitor.top));
    m_dpiScale = static_cast<float>(GetDpiForSystem()) / 96.0f;

    m_posX = monX;
    m_posY = monY;
    m_widthPx = monW;
    m_heightPx = monH;
    m_widthDip = static_cast<float>(monW) / m_dpiScale;
    m_heightDip = static_cast<float>(monH) / m_dpiScale;

    // 顶层无焦点内核级穿透窗口（绝不卡死桌面/绝不遮挡任何软件）
    m_hwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kLyricStageClass,
        L"LiquidGlassLyricsStage",
        WS_POPUP | WS_DISABLED,
        m_posX, m_posY, m_widthPx, m_heightPx,
        nullptr,
        nullptr,
        ctx.Instance(),
        this);
    if (!m_hwnd) {
        Destroy();
        return false;
    }

    SyncBounds(false);
    m_ctx->ApplyCaptureAffinity(m_hwnd);

    // 内存优化：SwapChain / DirectComposition 显存按需延迟创建（仅在真正播放音乐时分配，暂停自动释放）
    IDWriteFactory* dw = m_ctx->Graphics().DWriteFactory();
    if (!dw) {
        Destroy();
        return false;
    }

    auto resolveFontFamily = [&](std::initializer_list<const wchar_t*> candidates) -> const wchar_t* {
        Microsoft::WRL::ComPtr<IDWriteFontCollection> sysFonts;
        if (SUCCEEDED(dw->GetSystemFontCollection(&sysFonts)) && sysFonts) {
            for (const wchar_t* name : candidates) {
                UINT32 idx = 0;
                BOOL exists = FALSE;
                if (SUCCEEDED(sysFonts->FindFamilyName(name, &idx, &exists)) && exists) {
                    return name;
                }
            }
        }
        return L"Microsoft YaHei UI";
    };

    const wchar_t* serifFont = resolveFontFamily({ L"FZXiaoBiaoSong-B05S", L"STSong", L"SimSun", L"Microsoft YaHei UI" });
    const wchar_t* brushFont = resolveFontFamily({ L"STXingkai", L"STKaiti", L"KaiTi", L"Microsoft YaHei UI" });
    const wchar_t* monoFont  = resolveFontFamily({ L"Cascadia Mono", L"Consolas", L"Segoe UI" });
    const wchar_t* kaitiFont = resolveFontFamily({ L"STKaiti", L"KaiTi", L"Microsoft YaHei UI" });

    auto makeFmt = [&](const wchar_t* family, float size, DWRITE_FONT_WEIGHT weight,
                       DWRITE_TEXT_ALIGNMENT align,
                       Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) -> bool {
        if (FAILED(dw->CreateTextFormat(
                family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &out))) {
            return false;
        }
        out->SetTextAlignment(align);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        return true;
    };

    // 高级优雅衬线回退链 + 华文行楷回退链 + KTV 底部双语字幕格式
    if (!makeFmt(serifFont, 48.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, m_fmtSerifS) ||
        !makeFmt(serifFont, 70.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, m_fmtSerifM) ||
        !makeFmt(serifFont, 94.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, m_fmtSerifL) ||
        !makeFmt(serifFont, 118.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, m_fmtSerifXL) ||
        !makeFmt(brushFont, 116.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, m_fmtBrushXL) ||
        !makeFmt(monoFont, 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, m_fmtHudMono) ||
        !makeFmt(kaitiFont, 19.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtSubKaiti) ||
        !makeFmt(L"Microsoft YaHei UI", 28.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtKtvMain) ||
        !makeFmt(L"Microsoft YaHei UI", 16.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtKtvSub)) {
        Destroy();
        return false;
    }
    m_fmtSubKaiti->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    m_fmtKtvMain->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    m_fmtKtvSub->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

    const auto& cfg = m_ctx->ConfigMgr().Config();
    m_lyricMode = std::clamp(cfg.lyricMode, 0, 1);
    m_showTranslation = cfg.lyricsShowTranslation;
    m_mood = static_cast<MoodTheme>(std::clamp(cfg.lyricMood, 0, 4));

    ApplyMoodPalette(D2D1::ColorF(0.68f, 0.88f, 1.0f, 1.0f), false);
    m_fullscreenHidden = m_ctx->IsFullscreen();
    m_ctx->Media().AddListener(this, [this]() {
        OnMediaUpdated();
    });

    OnMediaUpdated();
    return true;
}

void LyricWidget::Destroy() {
    StopAnimLoop();
    if (m_ctx) {
        m_ctx->Media().RemoveListener(this);
    }
    m_currScene.glyphs.clear();
    m_prevScene.glyphs.clear();
    m_hudLayout.Reset();
    m_nextLayout.Reset();
    m_transLayout.Reset();

    m_fmtKtvSub.Reset();
    m_fmtKtvMain.Reset();
    m_fmtSubKaiti.Reset();
    m_fmtHudMono.Reset();
    m_fmtBrushXL.Reset();
    m_fmtSerifXL.Reset();
    m_fmtSerifL.Reset();
    m_fmtSerifM.Reset();
    m_fmtSerifS.Reset();

    ReleaseRenderResources();
    if (m_hwnd) {
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
    m_visible = false;
    m_masterAlpha = 0.0f;
    m_ctx = nullptr;
}

void LyricWidget::CycleStyle() {
    m_manualMoodOverride = true;
    m_mood = static_cast<MoodTheme>((static_cast<int>(m_mood) + 1) % 5);
    if (m_ctx) {
        m_ctx->ConfigMgr().Config().lyricMood = static_cast<int>(m_mood);
        m_ctx->ConfigMgr().Save();
    }
    const MediaState& media = m_ctx ? m_ctx->Media().State() : MediaState{};
    ApplyMoodPalette(media.coverAccent, media.hasCoverAccent);
    m_cachedHud.clear();
    RebuildCurrentScene();
    if (m_visible) {
        RenderFrame();
    }
}

void LyricWidget::RefreshConfig() {
    if (!m_ctx) return;
    const auto& cfg = m_ctx->ConfigMgr().Config();
    m_lyricMode = std::clamp(cfg.lyricMode, 0, 1);
    m_showTranslation = cfg.lyricsShowTranslation;
    m_mood = static_cast<MoodTheme>(std::clamp(cfg.lyricMood, 0, 4));
    if (m_hwnd) {
        m_ctx->ApplyCaptureAffinity(m_hwnd);
    }
    const MediaState& media = m_ctx->Media().State();
    ApplyMoodPalette(media.coverAccent, media.hasCoverAccent);
    m_cachedHud.clear();
    RebuildCurrentScene();
    if (m_visible) {
        RenderFrame();
    }
}

void LyricWidget::ApplyMoodPalette(D2D1_COLOR_F coverAccent, bool hasCoverAccent) {
    switch (m_mood) {
    case MoodTheme::MoonlightInk:
        m_moodName = L"月影银墨";
        m_inkColor = D2D1::ColorF(0.96f, 0.98f, 1.00f, 1.0f);
        m_targetAccent = D2D1::ColorF(0.66f, 0.88f, 1.00f, 1.0f);
        m_chromaA = D2D1::ColorF(0.95f, 0.72f, 0.42f, 1.0f);
        m_chromaB = D2D1::ColorF(0.32f, 0.90f, 1.00f, 1.0f);
        break;
    case MoodTheme::WarmAmber:
        m_moodName = L"胶片暖金";
        m_inkColor = D2D1::ColorF(0.99f, 0.97f, 0.93f, 1.0f);
        m_targetAccent = D2D1::ColorF(1.00f, 0.83f, 0.48f, 1.0f);
        m_chromaA = D2D1::ColorF(1.00f, 0.65f, 0.25f, 1.0f);
        m_chromaB = D2D1::ColorF(0.45f, 0.85f, 0.95f, 1.0f);
        break;
    case MoodTheme::RoseMist:
        m_moodName = L"绯雾微光";
        m_inkColor = D2D1::ColorF(1.00f, 0.97f, 0.98f, 1.0f);
        m_targetAccent = D2D1::ColorF(1.00f, 0.66f, 0.80f, 1.0f);
        m_chromaA = D2D1::ColorF(1.00f, 0.44f, 0.66f, 1.0f);
        m_chromaB = D2D1::ColorF(0.54f, 0.84f, 1.00f, 1.0f);
        break;
    case MoodTheme::JadeCinema:
        m_moodName = L"青瓷映画";
        m_inkColor = D2D1::ColorF(0.95f, 0.99f, 0.97f, 1.0f);
        m_targetAccent = D2D1::ColorF(0.50f, 0.94f, 0.82f, 1.0f);
        m_chromaA = D2D1::ColorF(0.32f, 0.92f, 0.76f, 1.0f);
        m_chromaB = D2D1::ColorF(0.68f, 0.78f, 1.00f, 1.0f);
        break;
    case MoodTheme::CoverSync:
    default:
        m_moodName = L"映画共鸣";
        m_inkColor = D2D1::ColorF(0.98f, 0.98f, 0.97f, 1.0f);
        if (hasCoverAccent) {
            float hh = 0.0f, ss = 0.0f, vv = 0.0f;
            RgbToHsv(coverAccent, hh, ss, vv);
            if (ss > 0.20f && vv > 0.18f) {
                m_targetAccent = HsvToRgb(hh, std::clamp(ss * 0.85f, 0.36f, 0.58f), 1.0f);
                m_chromaA = HsvToRgb(hh - 18.0f, 0.65f, 1.0f);
                m_chromaB = HsvToRgb(hh + 150.0f, 0.65f, 1.0f);
                break;
            }
        }
        m_targetAccent = D2D1::ColorF(0.98f, 0.84f, 0.56f, 1.0f);
        m_chromaA = D2D1::ColorF(0.96f, 0.68f, 0.28f, 1.0f);
        m_chromaB = D2D1::ColorF(0.32f, 0.88f, 0.98f, 1.0f);
        break;
    }
}

bool LyricWidget::CreateRenderResources() {
    ReleaseRenderResources();
    if (!m_ctx || !m_hwnd) return false;
    auto& gfx = m_ctx->Graphics();
    if (!gfx.CreateD2DDeviceContext(m_d2dContext)) return false;

    // 内存优化：高分屏（>1920px）采用 0.75x 物理后备缓冲 + DComp 硬件线性放大，
    // 兼顾 1920x1200 锐利电影排印画质，并将全屏 SwapChain 显存与私有内存降低 ~44%
    m_renderScale = (m_widthPx > 1920) ? 0.75f : 1.0f;
    m_backBufW = std::max<UINT>(1u, static_cast<UINT>(std::lround(static_cast<float>(m_widthPx) * m_renderScale)));
    m_backBufH = std::max<UINT>(1u, static_cast<UINT>(std::lround(static_cast<float>(m_heightPx) * m_renderScale)));

    if (!gfx.CreateSwapChainForComposition(m_backBufW, m_backBufH, m_swapChain)) {
        return false;
    }
    if (!BindBackBuffer()) return false;
    IDCompositionDesktopDevice* dcomp = gfx.DCompDevice();
    if (!dcomp) return false;
    if (FAILED(dcomp->CreateTargetForHwnd(m_hwnd, TRUE, &m_dcompTarget)) ||
        FAILED(dcomp->CreateVisual(&m_dcompVisual)) ||
        FAILED(m_dcompVisual->SetContent(m_swapChain.Get()))) {
        return false;
    }
    if (m_renderScale < 0.999f) {
        const float sx = static_cast<float>(m_widthPx) / static_cast<float>(m_backBufW);
        const float sy = static_cast<float>(m_heightPx) / static_cast<float>(m_backBufH);
        m_dcompVisual->SetTransform(D2D1::Matrix3x2F::Scale(sx, sy));
    }
    if (FAILED(m_dcompTarget->SetRoot(m_dcompVisual.Get())) ||
        FAILED(dcomp->Commit())) {
        return false;
    }
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &m_shadowBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &m_fillBrush);
    return true;
}

void LyricWidget::ReleaseRenderResources() {
    m_fillBrush.Reset();
    m_shadowBrush.Reset();
    if (m_d2dContext) {
        m_d2dContext->SetTarget(nullptr);
    }
    m_targetBitmap.Reset();
    m_dcompVisual.Reset();
    m_dcompTarget.Reset();
    m_swapChain.Reset();
    m_d2dContext.Reset();
}

bool LyricWidget::BindBackBuffer() {
    if (!m_swapChain || !m_d2dContext) return false;
    m_d2dContext->SetTarget(nullptr);
    m_targetBitmap.Reset();

    Microsoft::WRL::ComPtr<IDXGISurface> surface;
    if (FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&surface)))) return false;

    const float dpi = 96.0f * m_dpiScale * m_renderScale;
    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi, dpi);

    if (FAILED(m_d2dContext->CreateBitmapFromDxgiSurface(surface.Get(), &props, &m_targetBitmap))) return false;
    m_d2dContext->SetDpi(dpi, dpi);
    m_d2dContext->SetTarget(m_targetBitmap.Get());
    return true;
}

void LyricWidget::SyncBounds(bool elevateAboveDesktop) {
    if (!m_hwnd) return;
    m_allowElevate = true;
    SetWindowPos(
        m_hwnd,
        elevateAboveDesktop ? HWND_TOP : HWND_BOTTOM,
        m_posX, m_posY, m_widthPx, m_heightPx,
        SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    m_allowElevate = false;
}

void LyricWidget::SetFullscreenHidden(bool hidden) {
    m_fullscreenHidden = hidden;
    if (hidden) {
        StopAnimLoop();
        if (m_hwnd && m_visible) {
            ShowWindow(m_hwnd, SW_HIDE);
            m_visible = false;
        }
        m_masterAlpha = 0.0f;
        ReleaseRenderResources();
        m_prevScene.glyphs.clear();
        m_prevScene.glyphs.shrink_to_fit();
        m_hasPrevScene = false;
        if (m_ctx) {
            m_ctx->TrimProcessMemory();
        }
    } else {
        OnMediaUpdated();
    }
}

void LyricWidget::OnDesktopShown() {
    if (m_hwnd && m_visible && !m_fullscreenHidden) {
        SyncBounds(true);
    }
}

void LyricWidget::RefreshTheme(bool /*isLightTheme*/) {
    if (m_visible) RenderFrame();
}

void LyricWidget::RefreshDisplayGeometry() {
    if (!m_hwnd) return;
    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);
    const int monX = static_cast<int>(mi.rcMonitor.left);
    const int monY = static_cast<int>(mi.rcMonitor.top);
    const int monW = std::max(1, static_cast<int>(mi.rcMonitor.right - mi.rcMonitor.left));
    const int monH = std::max(1, static_cast<int>(mi.rcMonitor.bottom - mi.rcMonitor.top));
    m_dpiScale = static_cast<float>(GetDpiForWindow(m_hwnd)) / 96.0f;
    m_posX = monX;
    m_posY = monY;
    m_widthPx = monW;
    m_heightPx = monH;
    m_widthDip = static_cast<float>(monW) / m_dpiScale;
    m_heightDip = static_cast<float>(monH) / m_dpiScale;

    if (m_swapChain && m_d2dContext) {
        CreateRenderResources();
    }
    SyncBounds(false);
    RebuildCurrentScene();
    if (m_visible) RenderFrame();
}

void LyricWidget::OnDeviceLost() {
    ReleaseRenderResources();
}

void LyricWidget::OnDeviceRestored() {
    if (CreateRenderResources() && m_visible) RenderFrame();
}

void LyricWidget::OnMediaUpdated() {
    if (!m_ctx || !m_hwnd || m_fullscreenHidden) return;
    const MediaState& media = m_ctx->Media().State();
    const bool wantShow = media.isPlaying && media.hasSession &&
                          m_ctx->Media().IsLyricsEligibleSession() &&
                          !media.title.empty() && media.title != L"未在播放媒体";
    if (wantShow) {
        if (!m_swapChain) {
            if (!CreateRenderResources()) {
                return;
            }
        }
        if (!m_visible) {
            ShowWindow(m_hwnd, SW_SHOWNOACTIVATE);
            SyncBounds(false);
            m_visible = true;
        }
        if (m_currScene.glyphs.empty() && !m_currText.empty()) {
            RebuildCurrentScene();
        }
        StartAnimLoop();
        // 恢复播放当帧立刻推进一步并渲染，杜绝暂停再播放时的迟钝/延迟显现
        StepAnimation(0.033f);
        if (m_visible && m_masterAlpha > 0.002f) {
            RenderFrame();
        }
    } else if (m_visible || m_masterAlpha > 0.002f) {
        StartAnimLoop();
    }
}

void LyricWidget::StartAnimLoop() {
    if (!m_hwnd || m_animActive || m_fullscreenHidden) return;
    m_lastTickMs = GetTickCount64();
    m_animActive = true;
    SetTimer(m_hwnd, kTimerIdFrame, 33, nullptr);
}

void LyricWidget::StopAnimLoop() {
    if (m_hwnd && m_animActive) {
        KillTimer(m_hwnd, kTimerIdFrame);
    }
    m_animActive = false;
}

void LyricWidget::PlanNextCut(const std::wstring& text) {
    int cjkCount = 0;
    for (wchar_t ch : text) {
        if (ch >= 0x4E00 && ch <= 0x9FFF) ++cjkCount;
    }
    const bool isCjkShort = (cjkCount >= 3 && cjkCount <= 10);

    // 节奏编排：60% 电影大小字韵律横排 + 偶尔穿插诗意竖排 / 对角双段 / 行楷高潮（统一感强且不单调）
    uint32_t h = static_cast<uint32_t>(std::hash<std::wstring>{}(text) ^ (static_cast<size_t>(m_cutIndex) * 2654435761u));
    int roll = static_cast<int>(h % 10u);
    if (roll < 5) {
        m_currCut = SceneCut::CinemaRhythm;
    } else if (roll < 7) {
        m_currCut = SceneCut::BrushClimax;
    } else if (roll < 9) {
        m_currCut = SceneCut::DiagonalSplit;
    } else {
        m_currCut = isCjkShort ? SceneCut::VerticalPoem : SceneCut::CinemaRhythm;
    }

    // 漂浮 3x3 网格封面随分镜在左/右/中央后景优雅移动（避开右上角时钟卡片）
    switch (m_cutIndex % 4) {
    case 0: m_coverTargetX = 0.72f; m_coverTargetY = 0.50f; m_coverTargetTilt =  3.4f; break;
    case 1: m_coverTargetX = 0.24f; m_coverTargetY = 0.46f; m_coverTargetTilt = -3.0f; break;
    case 2: m_coverTargetX = 0.50f; m_coverTargetY = 0.47f; m_coverTargetTilt =  1.2f; break;
    default: m_coverTargetX = 0.70f; m_coverTargetY = 0.48f; m_coverTargetTilt = -2.8f; break;
    }
}

void LyricWidget::BuildSceneForText(const std::wstring& text, SceneCut cut, int cutOrd, LineScene& outScene) {
    outScene = {};
    outScene.cut = cut;
    if (!m_ctx || text.empty()) return;
    IDWriteFactory* dw = m_ctx->Graphics().DWriteFactory();
    if (!dw) return;

    auto tokens = TokenizeForRhythm(text);
    if (tokens.empty()) return;

    uint32_t seed = static_cast<uint32_t>(std::hash<std::wstring>{}(text) ^ (static_cast<size_t>(cutOrd) * 1103515245u));
    auto nextRand = [&]() -> float {
        seed = seed * 1664525u + 1013904223u;
        return static_cast<float>((seed >> 8) & 0xFFFFu) / 65535.0f;
    };

    // 镜头微倾角（复刻参考视频里 ±2.4° 电影级摇镜感）
    outScene.cameraTiltDeg = (cut == SceneCut::VerticalPoem) ? 0.0f : (((cutOrd % 2 == 0) ? -1.0f : 1.0f) * (1.2f + 1.6f * nextRand()));
    outScene.anchorXNorm = (cut == SceneCut::VerticalPoem) ? 0.50f : (0.46f + 0.08f * (nextRand() - 0.5f));
    outScene.anchorYNorm = 0.47f;

    // 统计有效字符数，决定大小字韵律分配：
    // 首字/句尾字/中段重音字放大至 L/XL，过渡连接字缩小至 S/M，形成诗意呼吸起伏！
    const int totalTok = static_cast<int>(tokens.size());
    int visibleCount = 0;
    for (const auto& tk : tokens) {
        if (tk != L" ") ++visibleCount;
    }

    // 选择 1~2 个视觉焦点字（染强调色 / 华文行楷点睛）
    int brushFocalIdx = (cut == SceneCut::BrushClimax && visibleCount >= 2) ? 0 : -1;
    int accentIdx = (visibleCount >= 4) ? (visibleCount - 1) : 0;

    // 针对超长句做等比缩放保护，绝不溢出屏幕左右边界
    float maxLineW = m_widthDip * 0.80f;

    int visOrd = 0;
    for (int i = 0; i < totalTok; ++i) {
        const std::wstring& tk = tokens[i];
        RhythmGlyph g;
        g.ch = tk;
        if (tk == L" ") {
            g.advanceW = 28.0f;
            g.glyphH = 50.0f;
            g.revealAt = (visibleCount > 1) ? (static_cast<float>(visOrd) / static_cast<float>(visibleCount) * 0.86f) : 0.0f;
            outScene.glyphs.push_back(std::move(g));
            continue;
        }

        // 大小字韵律规则（参考视频：「曾(XL) 经(S) 受(L) 过一些(S) 伤害(L)」「怕(XL) 爱(L) 再(S) 卷来(L)」）
        int tier = 1; // 0=S(48), 1=M(70), 2=L(94), 3=XL(118)
        if (visOrd == 0) {
            tier = 3; // 首字巨幕立势
        } else if (visOrd == visibleCount - 1) {
            tier = (visibleCount >= 5) ? 2 : 3; // 尾字重音收束
        } else if (visOrd == visibleCount / 2) {
            tier = 2; // 中段气口抬升
        } else {
            float r = nextRand();
            tier = (r < 0.58f) ? 0 : ((r < 0.86f) ? 1 : 2);
        }

        g.isBrush = (visOrd == brushFocalIdx);
        g.isAccent = (visOrd == accentIdx || visOrd == brushFocalIdx);
        g.revealAt = (visibleCount > 1) ? (static_cast<float>(visOrd) / static_cast<float>(visibleCount) * 0.86f) : 0.0f;

        IDWriteTextFormat* fmt = m_fmtSerifM.Get();
        if (g.isBrush) {
            fmt = m_fmtBrushXL.Get();
            g.fontSize = 116.0f;
        } else if (tier == 3) {
            fmt = m_fmtSerifXL.Get();
            g.fontSize = 118.0f;
        } else if (tier == 2) {
            fmt = m_fmtSerifL.Get();
            g.fontSize = 94.0f;
        } else if (tier == 1) {
            fmt = m_fmtSerifM.Get();
            g.fontSize = 70.0f;
        } else {
            fmt = m_fmtSerifS.Get();
            g.fontSize = 48.0f;
        }

        if (SUCCEEDED(dw->CreateTextLayout(tk.c_str(), static_cast<UINT32>(tk.size()), fmt, 600.0f, 160.0f, &g.layout))) {
            DWRITE_TEXT_METRICS m{};
            g.layout->GetMetrics(&m);
            g.advanceW = m.widthIncludingTrailingWhitespace + (g.fontSize >= 90.0f ? 6.0f : 3.0f);
            g.glyphH = m.height;
        }
        outScene.glyphs.push_back(std::move(g));
        ++visOrd;
    }

    // 按分镜排布坐标
    if (cut == SceneCut::VerticalPoem) {
        // 东亚诗意竖排：自上而下大小错落（带视口高度 72% 钳制防长句溢出上下边界）
        float curY = 0.0f;
        for (auto& g : outScene.glyphs) {
            if (g.ch == L" ") {
                curY += 22.0f;
                continue;
            }
            curY += g.fontSize * 0.90f;
        }
        const float maxH = std::max(240.0f, m_heightDip * 0.72f);
        const float vSqueeze = (curY > maxH && curY > 1.0f) ? (maxH / curY) : 1.0f;
        curY = 0.0f;
        for (auto& g : outScene.glyphs) {
            if (g.ch == L" ") {
                curY += 22.0f * vSqueeze;
                continue;
            }
            g.x = -g.advanceW * 0.5f;
            g.y = curY;
            curY += g.fontSize * 0.90f * vSqueeze;
        }
        outScene.totalH = curY;
        for (auto& g : outScene.glyphs) {
            g.y -= curY * 0.5f;
        }
    } else if (cut == SceneCut::DiagonalSplit && outScene.glyphs.size() >= 6) {
        // 对角双行大小字分栏（上半句左上，下半句右下）
        size_t splitAt = outScene.glyphs.size() / 2;
        for (size_t i = outScene.glyphs.size() / 3; i < (outScene.glyphs.size() * 2) / 3; ++i) {
            if (outScene.glyphs[i].ch == L" ") {
                splitAt = i;
                break;
            }
        }
        float w1 = 0.0f, w2 = 0.0f;
        for (size_t i = 0; i < splitAt; ++i) w1 += outScene.glyphs[i].advanceW;
        for (size_t i = splitAt; i < outScene.glyphs.size(); ++i) w2 += outScene.glyphs[i].advanceW;

        float x1 = -w1 * 0.5f - 84.0f;
        for (size_t i = 0; i < splitAt; ++i) {
            auto& g = outScene.glyphs[i];
            g.x = x1;
            // 视觉底基线对齐（小字自然贴齐大字下缘偏中，复刻视频高级错落感）
            g.y = -74.0f + (118.0f - g.fontSize) * 0.34f;
            x1 += g.advanceW;
        }
        float x2 = -w2 * 0.5f + 84.0f;
        for (size_t i = splitAt; i < outScene.glyphs.size(); ++i) {
            auto& g = outScene.glyphs[i];
            g.x = x2;
            g.y = 58.0f + (118.0f - g.fontSize) * 0.34f;
            x2 += g.advanceW;
        }
        outScene.totalW = std::max(w1, w2) + 168.0f;
    } else {
        // 经典电影单行大小字韵律横排（视频核心签名构图！）
        float totalW = 0.0f;
        for (const auto& g : outScene.glyphs) totalW += g.advanceW;
        float squeeze = (totalW > maxLineW && totalW > 1.0f) ? (maxLineW / totalW) : 1.0f;

        float curX = -totalW * 0.5f * squeeze;
        for (auto& g : outScene.glyphs) {
            g.x = curX;
            // 视觉基线微错落：大字顶天立地，小字略微下沉贴齐呼吸基线
            g.y = -80.0f + (118.0f - g.fontSize) * 0.36f;
            curX += g.advanceW * squeeze;
        }
        outScene.totalW = totalW * squeeze;
    }
}

void LyricWidget::RebuildCurrentScene() {
    if (!m_ctx) return;
    IDWriteFactory* dw = m_ctx->Graphics().DWriteFactory();
    if (!dw) return;

    BuildSceneForText(m_currText, m_currCut, m_cutIndex, m_currScene);

    const MediaState& media = m_ctx->Media().State();
    wchar_t hudBuf[256]{};
    swprintf_s(hudBuf, L"%02d  //  %s  ·  %s", (m_cutIndex % 99) + 1, media.title.c_str(), m_moodName.c_str());
    std::wstring hudStr(hudBuf);
    if (hudStr != m_cachedHud && m_fmtHudMono) {
        m_cachedHud = hudStr;
        m_hudLayout.Reset();
        dw->CreateTextLayout(hudStr.c_str(), static_cast<UINT32>(hudStr.size()), m_fmtHudMono.Get(), m_widthDip * 0.58f, 26.0f, &m_hudLayout);
    }

    m_nextLayout.Reset();
    if (!m_nextText.empty() && m_fmtSubKaiti) {
        dw->CreateTextLayout(m_nextText.c_str(), static_cast<UINT32>(m_nextText.size()), m_fmtSubKaiti.Get(), m_widthDip * 0.56f, 44.0f, &m_nextLayout);
    }
    m_transLayout.Reset();
    if (m_showTranslation && !m_currTrans.empty() && m_fmtKtvSub) {
        dw->CreateTextLayout(m_currTrans.c_str(), static_cast<UINT32>(m_currTrans.size()), m_fmtKtvSub.Get(), m_widthDip * 0.64f, 36.0f, &m_transLayout);
    }
}

void LyricWidget::StepAnimation(float dt) {
    if (!m_ctx) return;
    const MediaState& media = m_ctx->Media().State();
    const bool wantShow = !m_fullscreenHidden && media.isPlaying && media.hasSession &&
                          m_ctx->Media().IsLyricsEligibleSession() &&
                          !media.title.empty() && media.title != L"未在播放媒体";

    const float targetAlpha = wantShow ? 1.0f : 0.0f;
    m_masterAlpha = ApproachExp(m_masterAlpha, targetAlpha, wantShow ? 5.0f : 6.8f, dt);

    if (!wantShow && m_masterAlpha <= 0.002f) {
        m_masterAlpha = 0.0f;
        StopAnimLoop();
        if (m_hwnd && m_visible) {
            ShowWindow(m_hwnd, SW_HIDE);
            m_visible = false;
        }
        // 暂停/隐藏时彻底释放全屏 SwapChain 与旧句排版缓存，并归还工作集内存
        ReleaseRenderResources();
        m_prevScene.glyphs.clear();
        m_prevScene.glyphs.shrink_to_fit();
        m_currScene.glyphs.clear();
        m_currScene.glyphs.shrink_to_fit();
        m_hasPrevScene = false;
        if (m_ctx) {
            m_ctx->TrimProcessMemory();
        }
        return;
    }

    m_phaseSec += dt;
    if (m_phaseSec > 10000.0f) m_phaseSec -= 10000.0f;

    m_accentColor = ApproachColor(m_accentColor, m_targetAccent, 3.6f, dt);
    m_coverXNorm  = ApproachExp(m_coverXNorm,  m_coverTargetX,    2.4f, dt);
    m_coverYNorm  = ApproachExp(m_coverYNorm,  m_coverTargetY,    2.4f, dt);
    m_coverTiltDeg = ApproachExp(m_coverTiltDeg, m_coverTargetTilt, 2.6f, dt);
    m_camTiltDeg  = ApproachExp(m_camTiltDeg,  m_currScene.cameraTiltDeg, 3.2f, dt);

    std::wstring trackKey = media.title + L"|" + media.artist;
    if (trackKey != m_lastTrackKey) {
        m_lastTrackKey = trackKey;
        m_lastLyricIdx = -2;
        m_cutIndex = 0;
        m_currText.clear();
        m_nextText.clear();
        m_cachedHud.clear();
        m_hasPrevScene = false;
        m_prevScene = {};
        m_cutElapsed = 1.0f;
        m_smoothProgress = 0.0f;
        ApplyMoodPalette(media.coverAccent, media.hasCoverAccent);
        PlanNextCut(media.title);
        RebuildCurrentScene();
    }

    if (m_ctx->Media().HasLyrics() && media.hasTimeline) {
        std::wstring curr, next, trans;
        int idx = -1;
        double prog = 0.0;
        const double posSec = m_ctx->Media().CurrentPositionSec();
        m_ctx->Media().GetLyricTiming(posSec, curr, next, idx, prog, &trans);

        if (idx != m_lastLyricIdx) {
            if (!curr.empty()) {
                if (!m_currText.empty() && curr != m_currText && !m_currScene.glyphs.empty()) {
                    // 将旧分镜移入 3D 后景退场层（参考视频精髓：旧句退入虚化景深！）
                    m_prevScene = std::move(m_currScene);
                    m_hasPrevScene = true;
                }
                m_currText = curr;
                m_currTrans = trans;
                m_nextText = next;
                m_lastLyricIdx = idx;
                ++m_cutIndex;
                m_cutElapsed = 0.0f;
                m_smoothProgress = static_cast<float>(prog);
                PlanNextCut(curr);
                RebuildCurrentScene();
            } else {
                m_lastLyricIdx = idx;
                if (m_currText.empty()) {
                    m_currText = media.title;
                    PlanNextCut(m_currText);
                }
                m_nextText = !next.empty() ? next : ((media.artist == L"未知艺术家") ? L"" : media.artist);
                RebuildCurrentScene();
            }
        } else {
            if (next != m_nextText) {
                m_nextText = next;
                RebuildCurrentScene();
            }
            if (std::abs(static_cast<float>(prog) - m_smoothProgress) > 0.14f) {
                m_smoothProgress = static_cast<float>(prog);
            } else {
                m_smoothProgress = ApproachExp(m_smoothProgress, static_cast<float>(prog), 14.0f, dt);
            }
        }
    } else {
        if (m_currText != media.title) {
            m_hasPrevScene = false;
            m_currText = media.title;
            m_nextText = (media.artist == L"未知艺术家") ? L"" : media.artist;
            m_lastLyricIdx = -2;
            m_cutElapsed = 0.0f;
            m_smoothProgress = 1.0f;
            PlanNextCut(m_currText);
            RebuildCurrentScene();
        }
    }

    if (m_cutElapsed < 4.0f) {
        m_cutElapsed += dt;
    }
}

// ============================================================================
// 参考视频核心层次 1：3x3 细网格切分、微倾斜、柔和半透漂浮专辑封面景深层
// ============================================================================
void LyricWidget::DrawFloatingGridCover(ID2D1DeviceContext* dc, float W, float H, float a) {
    if (!m_ctx || !m_fillBrush) return;
    const MediaState& media = m_ctx->Media().State();
    if (!media.coverBitmap) return;

    const float side = std::min(W, H) * 0.30f;
    const float cx = W * m_coverXNorm + std::sin(m_phaseSec * 0.55f) * 10.0f;
    const float cy = H * m_coverYNorm + std::cos(m_phaseSec * 0.48f) * 8.0f;
    const D2D1_RECT_F r = D2D1::RectF(cx - side * 0.5f, cy - side * 0.5f, cx + side * 0.5f, cy + side * 0.5f);

    dc->SetTransform(D2D1::Matrix3x2F::Rotation(m_coverTiltDeg, D2D1::Point2F(cx, cy)));

    // 柔和暗底衬影
    if (m_shadowBrush) {
        m_shadowBrush->SetOpacity(0.24f * a);
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(r.left + 8.0f, r.top + 12.0f, r.right + 8.0f, r.bottom + 12.0f), 10.0f, 10.0f),
            m_shadowBrush.Get());
    }

    // 半透柔光专辑封面（克制 0.34 透明度，不破坏桌面通透感，却赋予惊人 MV 景深）
    dc->DrawBitmap(media.coverBitmap, r, 0.34f * a, D2D1_INTERPOLATION_MODE_LINEAR);

    // 标志性 3x3 电影分格细线 + 极细外框
    m_fillBrush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f * a));
    const float third = side / 3.0f;
    dc->DrawLine(D2D1::Point2F(r.left + third, r.top), D2D1::Point2F(r.left + third, r.bottom), m_fillBrush.Get(), 0.9f);
    dc->DrawLine(D2D1::Point2F(r.left + third * 2.0f, r.top), D2D1::Point2F(r.left + third * 2.0f, r.bottom), m_fillBrush.Get(), 0.9f);
    dc->DrawLine(D2D1::Point2F(r.left, r.top + third), D2D1::Point2F(r.right, r.top + third), m_fillBrush.Get(), 0.9f);
    dc->DrawLine(D2D1::Point2F(r.left, r.top + third * 2.0f), D2D1::Point2F(r.right, r.top + third * 2.0f), m_fillBrush.Get(), 0.9f);
    dc->DrawRectangle(r, m_fillBrush.Get(), 1.0f);

    dc->SetTransform(D2D1::Matrix3x2F::Identity());
}

// 轻量 4 向柔焦散景模拟（零离屏高斯模糊开销，却精准呈现视频中旧句退入 3D 景深虚化的高级感）
void LyricWidget::DrawSoftFocusGlyph(ID2D1DeviceContext* dc, IDWriteTextLayout* layout,
                                     D2D1_POINT_2F origin, D2D1_COLOR_F color, float alpha, float blurPx) {
    if (!layout || alpha <= 0.004f || !m_fillBrush) return;
    m_fillBrush->SetColor(D2D1::ColorF(color.r, color.g, color.b, alpha * 0.34f));
    dc->DrawTextLayout(D2D1::Point2F(origin.x - blurPx, origin.y - blurPx * 0.5f), layout, m_fillBrush.Get());
    dc->DrawTextLayout(D2D1::Point2F(origin.x + blurPx, origin.y + blurPx * 0.5f), layout, m_fillBrush.Get());
    dc->DrawTextLayout(D2D1::Point2F(origin.x - blurPx * 0.5f, origin.y + blurPx), layout, m_fillBrush.Get());
    dc->DrawTextLayout(D2D1::Point2F(origin.x + blurPx * 0.5f, origin.y - blurPx), layout, m_fillBrush.Get());
}

void LyricWidget::DrawLuminousGlyph(ID2D1DeviceContext* dc, IDWriteTextLayout* layout,
                                    D2D1_POINT_2F origin, D2D1_COLOR_F color, float alpha,
                                    float glowAmount, float chromaPx) {
    if (!layout || alpha <= 0.005f || !m_fillBrush) return;

    // 1. 柔和双层实体暗影（亮雪山与深蓝海均清晰锐利）
    if (m_shadowBrush) {
        m_shadowBrush->SetOpacity(0.28f * alpha);
        dc->DrawTextLayout(D2D1::Point2F(origin.x, origin.y + 4.2f), layout, m_shadowBrush.Get());
        m_shadowBrush->SetOpacity(0.54f * alpha);
        dc->DrawTextLayout(D2D1::Point2F(origin.x, origin.y + 1.8f), layout, m_shadowBrush.Get());
    }

    // 2. JIZURA 瞬态微色散（仅字刚点亮的 0.2s 内轻闪，克制高级）
    if (chromaPx > 0.25f) {
        m_fillBrush->SetColor(D2D1::ColorF(m_chromaA.r, m_chromaA.g, m_chromaA.b, 0.42f * alpha));
        dc->DrawTextLayout(D2D1::Point2F(origin.x - chromaPx, origin.y), layout, m_fillBrush.Get());
        m_fillBrush->SetColor(D2D1::ColorF(m_chromaB.r, m_chromaB.g, m_chromaB.b, 0.42f * alpha));
        dc->DrawTextLayout(D2D1::Point2F(origin.x + chromaPx, origin.y), layout, m_fillBrush.Get());
    }

    // 3. 电影级柔光晕（参考视频发光宋体质感）
    if (glowAmount > 0.02f) {
        m_fillBrush->SetColor(D2D1::ColorF(color.r, color.g, color.b, 0.20f * glowAmount * alpha));
        dc->DrawTextLayout(D2D1::Point2F(origin.x - 1.8f, origin.y), layout, m_fillBrush.Get());
        dc->DrawTextLayout(D2D1::Point2F(origin.x + 1.8f, origin.y), layout, m_fillBrush.Get());
        dc->DrawTextLayout(D2D1::Point2F(origin.x, origin.y - 1.8f), layout, m_fillBrush.Get());
        dc->DrawTextLayout(D2D1::Point2F(origin.x, origin.y + 1.8f), layout, m_fillBrush.Get());
    }

    // 4. 锐利主体
    m_fillBrush->SetColor(D2D1::ColorF(color.r, color.g, color.b, alpha));
    dc->DrawTextLayout(origin, layout, m_fillBrush.Get());
}

// ============================================================================
// 参考视频核心层次 2：上一句 3D 景深退场虚化残留（向后缩小、轻微上移、散景虚化）
// ============================================================================
void LyricWidget::DrawRecedingPrevScene(ID2D1DeviceContext* dc, float W, float H, float a) {
    if (!m_hasPrevScene || m_prevScene.glyphs.empty()) return;

    const float recT = std::clamp(m_cutElapsed / 1.8f, 0.0f, 1.0f);
    const float ease = EaseOutQuart(recT);
    const float alpha = (1.0f - ease * 0.72f) * 0.34f * a;
    if (alpha <= 0.01f) return;

    const float cx = W * m_prevScene.anchorXNorm;
    const float cy = H * m_prevScene.anchorYNorm - 54.0f * ease;
    const float scale = 1.0f - 0.16f * ease;
    const float blurPx = 2.2f + 4.2f * ease;

    D2D1_MATRIX_3X2_F tf = D2D1::Matrix3x2F::Scale(scale, scale, D2D1::Point2F(cx, cy)) *
                           D2D1::Matrix3x2F::Rotation(m_prevScene.cameraTiltDeg * 0.7f, D2D1::Point2F(cx, cy));
    dc->SetTransform(tf);

    for (const auto& g : m_prevScene.glyphs) {
        if (!g.layout) continue;
        DrawSoftFocusGlyph(dc, g.layout.Get(), D2D1::Point2F(cx + g.x, cy + g.y), m_inkColor, alpha, blurPx);
    }

    dc->SetTransform(D2D1::Matrix3x2F::Identity());
}

// ============================================================================
// 参考视频 × JIZURA 核心前景层：大小字错落韵律 + 逐字微光浮现 + 镜头微倾 + 极简角标
// ============================================================================
void LyricWidget::DrawActiveScene(ID2D1DeviceContext* dc, float W, float H, float a) {
    if (m_currScene.glyphs.empty()) return;

    const float cx = W * m_currScene.anchorXNorm;
    const float cy = H * m_currScene.anchorYNorm + std::sin(m_phaseSec * 1.15f) * 3.0f;
    const bool hasLyrics = m_ctx && m_ctx->Media().HasLyrics();

    // 镜头整体轻微呼吸推近（1.04 -> 1.00）+ 平滑镜头微倾
    const float enterEase = EaseOutExpo(std::clamp(m_cutElapsed / 0.55f, 0.0f, 1.0f));
    const float camScale = 1.035f - 0.035f * enterEase;
    D2D1_MATRIX_3X2_F camTf = D2D1::Matrix3x2F::Scale(camScale, camScale, D2D1::Point2F(cx, cy)) *
                              D2D1::Matrix3x2F::Rotation(m_camTiltDeg, D2D1::Point2F(cx, cy));
    dc->SetTransform(camTf);

    // 融合 JIZURA 极简平面装饰：仅在竖排/对角分镜中绘制 1px 细罫线与角标，绝不遮挡画面
    if (m_fillBrush) {
        if (m_currScene.cut == SceneCut::VerticalPoem) {
            const float lx = cx + 68.0f;
            const float halfH = std::max(140.0f, m_currScene.totalH * 0.48f) * enterEase;
            m_fillBrush->SetColor(D2D1::ColorF(m_accentColor.r, m_accentColor.g, m_accentColor.b, 0.62f * a));
            dc->FillRectangle(D2D1::RectF(lx, cy - halfH, lx + 1.4f, cy + halfH), m_fillBrush.Get());
        } else if (m_currScene.cut == SceneCut::DiagonalSplit) {
            const float halfW = std::min(W * 0.38f, std::max(240.0f, m_currScene.totalW * 0.52f));
            const float tick = 22.0f * enterEase;
            m_fillBrush->SetColor(D2D1::ColorF(m_accentColor.r, m_accentColor.g, m_accentColor.b, 0.68f * a));
            // 左上 & 右下 1px 精细裁切角标
            dc->FillRectangle(D2D1::RectF(cx - halfW, cy - 122.0f, cx - halfW + tick, cy - 120.5f), m_fillBrush.Get());
            dc->FillRectangle(D2D1::RectF(cx - halfW, cy - 122.0f, cx - halfW + 1.5f, cy - 122.0f + tick), m_fillBrush.Get());
            dc->FillRectangle(D2D1::RectF(cx + halfW - tick, cy + 128.0f, cx + halfW, cy + 129.5f), m_fillBrush.Get());
            dc->FillRectangle(D2D1::RectF(cx + halfW - 1.5f, cy + 129.5f - tick, cx + halfW, cy + 129.5f), m_fillBrush.Get());
        }
    }

    // 逐字微光浮现（每个字按 revealAt 依次从柔焦幽暗点亮为锐利发光！）
    for (const auto& g : m_currScene.glyphs) {
        if (!g.layout) continue;

        float reveal = 1.0f;
        if (hasLyrics) {
            // 未轮到的字保留 16% 柔焦微影（还原视频中后半句隐约若现的电影景深感！）
            const float lead = m_smoothProgress + 0.08f;
            if (lead < g.revealAt) {
                DrawSoftFocusGlyph(dc, g.layout.Get(), D2D1::Point2F(cx + g.x, cy + g.y + 8.0f),
                                   m_inkColor, 0.22f * enterEase * a, 2.6f);
                continue;
            }
            reveal = std::clamp((lead - g.revealAt) / 0.16f, 0.0f, 1.0f);
        } else {
            reveal = std::clamp((m_cutElapsed - g.revealAt * 0.55f) / 0.34f, 0.0f, 1.0f);
            if (reveal <= 0.001f) continue;
        }

        const float ease = EaseOutExpo(reveal);
        const float liftY = 16.0f * (1.0f - ease);
        const float glow = (1.0f - 0.45f * ease) + (g.isAccent ? 0.55f : 0.25f);
        const float chroma = (1.0f - ease) * 3.2f;
        const D2D1_COLOR_F col = g.isAccent ? m_accentColor : m_inkColor;

        DrawLuminousGlyph(dc, g.layout.Get(), D2D1::Point2F(cx + g.x, cy + g.y + liftY),
                          col, (0.25f + 0.75f * ease) * a, glow, chroma);
    }

    // 极简微光进度圆点（参考视频里在字下方轻盈游走的白色微光小点）
    if (hasLyrics && m_currScene.cut != SceneCut::VerticalPoem && m_fillBrush) {
        const float span = std::max(180.0f, m_currScene.totalW * 0.72f);
        const float dotX = cx - span * 0.5f + span * std::clamp(m_smoothProgress, 0.0f, 1.0f);
        const float dotY = cy + 92.0f;
        m_fillBrush->SetColor(D2D1::ColorF(m_accentColor.r, m_accentColor.g, m_accentColor.b, 0.28f * a));
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotX, dotY), 6.5f, 6.5f), m_fillBrush.Get());
        m_fillBrush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f * a));
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotX, dotY), 2.8f, 2.8f), m_fillBrush.Get());
    }

    dc->SetTransform(D2D1::Matrix3x2F::Identity());
}

void LyricWidget::DrawMinimalHud(ID2D1DeviceContext* dc, float W, float H, float a) {
    if (m_hudLayout && m_fillBrush) {
        m_fillBrush->SetColor(D2D1::ColorF(m_accentColor.r, m_accentColor.g, m_accentColor.b, 0.72f * a));
        dc->FillRectangle(D2D1::RectF(W * 0.048f, H * 0.062f, W * 0.048f + 3.0f, H * 0.062f + 14.0f), m_fillBrush.Get());
        DrawLuminousGlyph(dc, m_hudLayout.Get(), D2D1::Point2F(W * 0.048f + 10.0f, H * 0.056f), m_inkColor, 0.62f * a, 0.0f, 0.0f);
    }

    if (m_transLayout) {
        const float sideW = W * 0.64f;
        DrawLuminousGlyph(dc, m_transLayout.Get(), D2D1::Point2F((W - sideW) * 0.5f, H * 0.67f), m_accentColor, 0.78f * a, 0.15f, 0.0f);
    }
    if (m_nextLayout) {
        const float sideW = W * 0.56f;
        DrawLuminousGlyph(dc, m_nextLayout.Get(), D2D1::Point2F((W - sideW) * 0.5f, H * 0.80f), m_inkColor, 0.36f * a, 0.0f, 0.0f);
    }
}

void LyricWidget::DrawBottomKtvBar(ID2D1DeviceContext* dc, float W, float H, float a) {
    if (!m_ctx || !m_fmtKtvMain || !m_fillBrush) return;
    IDWriteFactory* dw = m_ctx->Graphics().DWriteFactory();
    if (!dw || m_currText.empty()) return;

    const bool hasSub = m_showTranslation && !m_currTrans.empty();
    const std::wstring& subLine = hasSub ? m_currTrans : m_nextText;
    const float barW = std::min(W * 0.74f, 820.0f);
    const float barH = subLine.empty() ? 58.0f : 86.0f;
    const float barL = (W - barW) * 0.5f;
    // 悬停在底部底栏 / Dock 上方 86 DIP，绝不遮挡操作区
    const float barT = H - barH - 88.0f;
    const D2D1_RECT_F pillR = D2D1::RectF(barL, barT, barL + barW, barT + barH);

    // 轻盈液态玻璃字幕底座（高可读且通透）
    if (m_shadowBrush) {
        m_shadowBrush->SetOpacity(0.32f * a);
        dc->FillRoundedRectangle(D2D1::RoundedRect(pillR, 20.0f, 20.0f), m_shadowBrush.Get());
    }
    m_fillBrush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f * a));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(pillR, 20.0f, 20.0f), m_fillBrush.Get(), 0.9f);

    // 主歌词行：底色柔白 + 卡拉 OK 进度裁剪扫光高亮
    Microsoft::WRL::ComPtr<IDWriteTextLayout> mainLayout;
    if (SUCCEEDED(dw->CreateTextLayout(m_currText.c_str(), static_cast<UINT32>(m_currText.size()),
                                       m_fmtKtvMain.Get(), barW - 36.0f, 40.0f, &mainLayout)) && mainLayout) {
        const float textX = barL + 18.0f;
        const float textY = barT + (subLine.empty() ? 9.0f : 8.0f);
        DWRITE_TEXT_METRICS tm{};
        mainLayout->GetMetrics(&tm);

        DrawLuminousGlyph(dc, mainLayout.Get(), D2D1::Point2F(textX, textY), m_inkColor, 0.58f * a, 0.0f, 0.0f);
        const float sweepX = textX + tm.left + tm.widthIncludingTrailingWhitespace * std::clamp(m_smoothProgress, 0.0f, 1.0f);
        dc->PushAxisAlignedClip(D2D1::RectF(barL, barT, sweepX, barT + 50.0f), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        DrawLuminousGlyph(dc, mainLayout.Get(), D2D1::Point2F(textX, textY), m_accentColor, 0.98f * a, 0.45f, 0.0f);
        dc->PopAxisAlignedClip();
    }

    // 双语翻译 / 下一句预览行
    if (!subLine.empty() && m_fmtKtvSub) {
        Microsoft::WRL::ComPtr<IDWriteTextLayout> subLayout;
        if (SUCCEEDED(dw->CreateTextLayout(subLine.c_str(), static_cast<UINT32>(subLine.size()),
                                           m_fmtKtvSub.Get(), barW - 44.0f, 28.0f, &subLayout)) && subLayout) {
            DrawLuminousGlyph(dc, subLayout.Get(), D2D1::Point2F(barL + 22.0f, barT + 50.0f),
                              m_inkColor, (hasSub ? 0.84f : 0.48f) * a, 0.0f, 0.0f);
        }
    }
}

void LyricWidget::RenderFrame() {
    if (!m_d2dContext || !m_swapChain || !m_ctx || !m_visible || m_masterAlpha <= 0.002f) return;
    ID2D1DeviceContext* dc = m_d2dContext.Get();

    dc->BeginDraw();
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    if (m_lyricMode == 1) {
        DrawBottomKtvBar(dc, m_widthDip, m_heightDip, m_masterAlpha);
    } else {
        // 三层电影景深合成：1. 3x3网格漂浮封面 -> 2. 虚化退场旧句 -> 3. 锐利大小字逐字微光前景 -> 4. 极简 HUD
        DrawFloatingGridCover(dc, m_widthDip, m_heightDip, m_masterAlpha);
        DrawRecedingPrevScene(dc, m_widthDip, m_heightDip, m_masterAlpha);
        DrawActiveScene(dc, m_widthDip, m_heightDip, m_masterAlpha);
        DrawMinimalHud(dc, m_widthDip, m_heightDip, m_masterAlpha);
    }

    HRESULT hr = dc->EndDraw();
    if (SUCCEEDED(hr)) {
        hr = m_swapChain->Present(0, DXGI_PRESENT_DO_NOT_WAIT);
        if (SUCCEEDED(hr)) {
            if (IDCompositionDesktopDevice* dcomp = m_ctx->Graphics().DCompDevice()) {
                dcomp->Commit();
            }
            return;
        }
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;
    }
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == D2DERR_RECREATE_TARGET) {
        m_ctx->HandleDeviceLost();
    }
}

LRESULT CALLBACK LyricWidget::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    LyricWidget* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<LyricWidget*>(cs->lpCreateParams);
        if (self) self->m_hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<LyricWidget*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->HandleMessage(msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT LyricWidget::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_WINDOWPOSCHANGING: {
        auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
        if (wp && !m_allowElevate) {
            wp->hwndInsertAfter = HWND_BOTTOM;
            wp->flags |= SWP_NOACTIVATE;
        }
        return 0;
    }
    case WM_TIMER:
        if (wParam == kTimerIdFrame) {
            uint64_t nowMs = GetTickCount64();
            float dt = (m_lastTickMs > 0)
                ? std::clamp(static_cast<float>(nowMs - m_lastTickMs) / 1000.0f, 0.008f, 0.06f)
                : 0.033f;
            m_lastTickMs = nowMs;
            StepAnimation(dt);
            if (m_visible && m_masterAlpha > 0.002f) {
                RenderFrame();
            }
        }
        return 0;
    case WM_DPICHANGED:
        RefreshDisplayGeometry();
        return 0;
    default:
        return DefWindowProcW(m_hwnd, msg, wParam, lParam);
    }
}

} // namespace lg
