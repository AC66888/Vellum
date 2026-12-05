#include "modules/settings/SettingsWindow.h"
#include "core/AppContext.h"
#include "core/DesktopHelper.h"
#include "core/GlassBackdrop.h"
#include "modules/dock/DockModule.h"
#include "modules/island/IslandModule.h"
#include "modules/statusbar/StatusBarModule.h"
#include "modules/wallpaper/WallpaperModule.h"
#include "modules/widgets/WidgetManager.h"

#include <commdlg.h>
#include <dwmapi.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>

namespace lg {

namespace {
constexpr wchar_t kSettingsOverlayClass[] = L"LiquidGlassSettingsOverlay";
constexpr wchar_t kSettingsBackdropClass[] = L"LiquidGlassSettingsBackdrop";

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

constexpr D2D1_RECT_F kCloseBtn = { 516.0f, 14.0f, 544.0f, 42.0f };
constexpr D2D1_RECT_F kTitleBar = { 0.0f, 0.0f, 512.0f, 48.0f };

// 模块开关（5 个）
constexpr D2D1_RECT_F kSwDock = { 24.0f, 82.0f, 186.0f, 114.0f };
constexpr D2D1_RECT_F kSwClock = { 200.0f, 82.0f, 362.0f, 114.0f };
constexpr D2D1_RECT_F kSwMusic = { 376.0f, 82.0f, 536.0f, 114.0f };
constexpr D2D1_RECT_F kSwIsland = { 24.0f, 122.0f, 186.0f, 154.0f };
constexpr D2D1_RECT_F kSwWall = { 200.0f, 122.0f, 362.0f, 154.0f };
constexpr D2D1_RECT_F kSwPet = { 376.0f, 122.0f, 536.0f, 154.0f };

// Dock 外观滑块（4 个）
constexpr D2D1_RECT_F kSlOpacity = { 130.0f, 198.0f, 476.0f, 220.0f };
constexpr D2D1_RECT_F kSlRadius = { 130.0f, 232.0f, 476.0f, 254.0f };
constexpr D2D1_RECT_F kSlIconSize = { 130.0f, 266.0f, 476.0f, 288.0f };
constexpr D2D1_RECT_F kSlMaxScale = { 130.0f, 300.0f, 476.0f, 322.0f };

// 壁纸控制区
constexpr D2D1_RECT_F kBtnPickWall = { 24.0f, 366.0f, 174.0f, 396.0f };
constexpr D2D1_RECT_F kBtnFitFill = { 188.0f, 366.0f, 246.0f, 396.0f };
constexpr D2D1_RECT_F kBtnFitContain = { 252.0f, 366.0f, 310.0f, 396.0f };
constexpr D2D1_RECT_F kBtnFitCenter = { 316.0f, 366.0f, 374.0f, 396.0f };
constexpr D2D1_RECT_F kBtnRestoreWall = { 390.0f, 366.0f, 536.0f, 396.0f };

// 系统与配置区
constexpr D2D1_RECT_F kSwHideTaskbar = { 24.0f, 462.0f, 206.0f, 494.0f };
constexpr D2D1_RECT_F kSwAutoStart = { 216.0f, 462.0f, 372.0f, 494.0f };
constexpr D2D1_RECT_F kSwLyrics = { 382.0f, 462.0f, 536.0f, 494.0f };

// AI 额度与邮箱绑定区（DPAPI 加密存储）
constexpr D2D1_RECT_F kBtnAddAi = { 24.0f, 504.0f, 214.0f, 536.0f };
constexpr D2D1_RECT_F kBtnAddMail = { 224.0f, 504.0f, 424.0f, 536.0f };
constexpr D2D1_RECT_F kBtnClearAccounts = { 434.0f, 504.0f, 536.0f, 536.0f };

// 预设与任务栏急救
constexpr D2D1_RECT_F kBtnExport = { 24.0f, 546.0f, 180.0f, 578.0f };
constexpr D2D1_RECT_F kBtnImport = { 190.0f, 546.0f, 346.0f, 578.0f };
constexpr D2D1_RECT_F kBtnRestoreTaskbar = { 356.0f, 546.0f, 536.0f, 578.0f };

} // namespace

SettingsWindow::~SettingsWindow() {
    Shutdown();
}

bool SettingsWindow::Init(AppContext& ctx) {
    m_ctx = &ctx;
    m_isLightTheme = ctx.IsLightTheme();
    return true;
}

void SettingsWindow::Shutdown() {
    CloseNow();
    m_ctx = nullptr;
}

void SettingsWindow::Toggle() {
    if (m_isOpen) {
        CloseNow();
    } else {
        OpenWindow();
    }
}

bool SettingsWindow::OpenWindow() {
    if (!m_ctx) {
        return false;
    }
    if (m_isOpen && m_overlayHwnd) {
        SetForegroundWindow(m_overlayHwnd);
        return true;
    }

    m_isLightTheme = m_ctx->IsLightTheme();
    m_statusMsg.clear();
    HINSTANCE hInst = m_ctx->Instance();

    WNDCLASSEXW wcOverlay{};
    wcOverlay.cbSize = sizeof(wcOverlay);
    wcOverlay.lpfnWndProc = &SettingsWindow::OverlayWndProc;
    wcOverlay.hInstance = hInst;
    wcOverlay.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wcOverlay.lpszClassName = kSettingsOverlayClass;
    RegisterClassExW(&wcOverlay);

    WNDCLASSEXW wcBackdrop{};
    wcBackdrop.cbSize = sizeof(wcBackdrop);
    wcBackdrop.lpfnWndProc = &SettingsWindow::BackdropWndProc;
    wcBackdrop.hInstance = hInst;
    wcBackdrop.lpszClassName = kSettingsBackdropClass;
    RegisterClassExW(&wcBackdrop);

    m_overlayHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_APPWINDOW,
        kSettingsOverlayClass,
        L"LiquidGlass 设置中心",
        WS_POPUP,
        0, 0, 100, 100,
        nullptr,
        nullptr,
        hInst,
        this);
    if (!m_overlayHwnd) {
        CloseNow();
        return false;
    }

    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);

    m_dpiScale = static_cast<float>(GetDpiForWindow(m_overlayHwnd)) / 96.0f;
    m_widthPx = static_cast<int>(std::lround(kWinW * m_dpiScale));
    m_heightPx = static_cast<int>(std::lround(kWinH * m_dpiScale));
    m_posX = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - m_widthPx) / 2;
    m_posY = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - m_heightPx) / 2;

    if (!CreateRenderResources() || !CreateTextFormats()) {
        CloseNow();
        return false;
    }

    m_isOpen = true;
    SyncBounds();
    ShowWindow(m_overlayHwnd, SW_SHOW);
    SetForegroundWindow(m_overlayHwnd);
    RenderNow();
    return true;
}

void SettingsWindow::CloseNow() {
    m_centerFmt.Reset();
    m_labelFmt.Reset();
    m_secFmt.Reset();
    m_headerFmt.Reset();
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
    m_draggingWindow = false;
    m_draggingSlider = 0;

    if (wasOpen && m_ctx) {
        m_ctx->TrimProcessMemory();
    }
}

bool SettingsWindow::CreateRenderResources() {
    ReleaseRenderResources();
    if (!m_ctx || !m_overlayHwnd) {
        return false;
    }
    auto& g = m_ctx->Graphics();
    if (!g.CreateD2DDeviceContext(m_d2dContext) ||
        !g.CreateSwapChainForComposition(static_cast<UINT>(m_widthPx), static_cast<UINT>(m_heightPx), m_swapChain) ||
        !BindBackBuffer()) {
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

void SettingsWindow::ReleaseRenderResources() {
    if (m_d2dContext) {
        m_d2dContext->SetTarget(nullptr);
    }
    m_targetBitmap.Reset();
    m_dcompVisual.Reset();
    m_dcompTarget.Reset();
    m_swapChain.Reset();
    m_d2dContext.Reset();
}

bool SettingsWindow::BindBackBuffer() {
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

bool SettingsWindow::CreateTextFormats() {
    if (!m_ctx) {
        return false;
    }
    IDWriteFactory* dw = m_ctx->Graphics().DWriteFactory();
    if (!dw) {
        return false;
    }
    auto makeFmt = [&](float size, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT align,
                       Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) -> bool {
        if (FAILED(dw->CreateTextFormat(L"Segoe UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                        DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &out))) {
            return false;
        }
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        out->SetTextAlignment(align);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
        if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(out.Get(), &ellipsis))) {
            out->SetTrimming(&trim, ellipsis.Get());
        }
        return true;
    };
    return makeFmt(16.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, m_headerFmt) &&
           makeFmt(13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, m_secFmt) &&
           makeFmt(12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, m_labelFmt) &&
           makeFmt(12.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, m_centerFmt);
}

void SettingsWindow::ApplyBackdropAcrylic(bool /*isLightTheme*/) {
    GlassBackdrop::ApplyAcrylic(m_backdropHwnd, 0x0A000000u);
}

void SettingsWindow::SyncBounds() {
    if (!m_overlayHwnd) {
        return;
    }
    SetWindowPos(m_overlayHwnd, HWND_TOP, m_posX, m_posY, m_widthPx, m_heightPx, SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

void SettingsWindow::OnThemeChanged(bool isLightTheme) {
    m_isLightTheme = isLightTheme;
    if (m_isOpen) {
        ApplyBackdropAcrylic(isLightTheme);
        RenderNow();
    }
}

void SettingsWindow::OnDeviceLost() {
    if (m_isOpen) {
        ReleaseRenderResources();
    }
}

void SettingsWindow::OnDeviceRestored() {
    if (m_isOpen && CreateRenderResources()) {
        RenderNow();
    }
}

void SettingsWindow::RenderNow() {
    if (!m_isOpen || !m_d2dContext || !m_swapChain || !m_ctx) {
        return;
    }
    using Microsoft::WRL::ComPtr;
    const auto& cfg = m_ctx->ConfigMgr().Config();

    m_d2dContext->BeginDraw();
    m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
    m_d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    // 1. GPU 硬件液态玻璃背景与 1px 高光描边
    GlassBackdrop::DrawLiquidGlassSurface(
        m_d2dContext.Get(),
        m_ctx->Graphics().D2DFactory(),
        m_ctx->Graphics().BlurredWallpaper(),
        m_ctx->Graphics().WallpaperMonitorRect(),
        D2D1::RectF(0.0f, 0.0f, kWinW, kWinH),
        kCornerRadius,
        static_cast<float>(m_posX),
        static_cast<float>(m_posY),
        m_dpiScale,
        1.0f,
        m_isLightTheme,
        false);

    D2D1_COLOR_F fgCol = m_isLightTheme ? D2D1::ColorF(0.08f, 0.10f, 0.14f, 0.96f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f);
    D2D1_COLOR_F subCol = m_isLightTheme ? D2D1::ColorF(0.20f, 0.26f, 0.36f, 0.72f) : D2D1::ColorF(0.80f, 0.87f, 0.96f, 0.70f);
    ComPtr<ID2D1SolidColorBrush> fgBrush, subBrush, cardBrush, hoverBrush, accentBrush, trackBrush, okBrush;
    m_d2dContext->CreateSolidColorBrush(fgCol, &fgBrush);
    m_d2dContext->CreateSolidColorBrush(subCol, &subBrush);
    m_d2dContext->CreateSolidColorBrush(
        m_isLightTheme ? D2D1::ColorF(0.10f, 0.16f, 0.28f, 0.08f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f), &cardBrush);
    m_d2dContext->CreateSolidColorBrush(
        m_isLightTheme ? D2D1::ColorF(0.10f, 0.16f, 0.28f, 0.15f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f), &hoverBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.32f, 0.68f, 1.0f, 0.92f), &accentBrush);
    m_d2dContext->CreateSolidColorBrush(
        m_isLightTheme ? D2D1::ColorF(0.10f, 0.16f, 0.28f, 0.18f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.20f), &trackBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.32f, 0.88f, 0.56f, 0.95f), &okBrush);

    // 标题栏与关闭按钮
    m_d2dContext->DrawTextW(L"LiquidGlass 设置中心", 16, m_headerFmt.Get(), D2D1::RectF(24.0f, 12.0f, 400.0f, 44.0f), fgBrush.Get());
    m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(kCloseBtn, 10.0f, 10.0f),
                                       PtInRectF(kCloseBtn, m_mouseDipX, m_mouseDipY) ? hoverBrush.Get() : cardBrush.Get());
    m_d2dContext->DrawTextW(L"×", 1, m_centerFmt.Get(), kCloseBtn, fgBrush.Get());

    auto drawToggle = [&](const D2D1_RECT_F& r, const wchar_t* label, bool on) {
        m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(r, 10.0f, 10.0f),
                                           PtInRectF(r, m_mouseDipX, m_mouseDipY) ? hoverBrush.Get() : cardBrush.Get());
        m_d2dContext->DrawTextW(label, static_cast<UINT32>(wcslen(label)), m_labelFmt.Get(),
                                D2D1::RectF(r.left + 12.0f, r.top, r.right - 46.0f, r.bottom), fgBrush.Get());
        D2D1_RECT_F pill = D2D1::RectF(r.right - 42.0f, (r.top + r.bottom) * 0.5f - 9.0f, r.right - 10.0f, (r.top + r.bottom) * 0.5f + 9.0f);
        m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(pill, 9.0f, 9.0f), on ? accentBrush.Get() : trackBrush.Get());
        float knobX = on ? (pill.right - 9.0f) : (pill.left + 9.0f);
        m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, (pill.top + pill.bottom) * 0.5f), 6.5f, 6.5f), fgBrush.Get());
    };

    // 2. 模块开关
    m_d2dContext->DrawTextW(L"模块独立开关（关闭即销毁窗口与显存）", 18, m_secFmt.Get(), D2D1::RectF(24.0f, 54.0f, 400.0f, 76.0f), subBrush.Get());
    drawToggle(kSwDock, L"悬浮 Dock", m_refs.dock ? m_refs.dock->IsEnabled() : cfg.dockEnabled);
    drawToggle(kSwClock, L"时钟小组件", m_refs.widgets ? m_refs.widgets->IsWidgetEnabled(WidgetManager::WidgetId::Clock) : cfg.clockWidget.enabled);
    drawToggle(kSwMusic, L"音乐小组件", m_refs.widgets ? m_refs.widgets->IsWidgetEnabled(WidgetManager::WidgetId::Music) : cfg.musicWidget.enabled);
    drawToggle(kSwIsland, L"灵动岛", m_refs.island ? m_refs.island->IsEnabled() : cfg.islandEnabled);
    drawToggle(kSwWall, L"壁纸引擎", m_refs.wallpaper ? m_refs.wallpaper->IsEnabled() : cfg.wallpaper.enabled);
    drawToggle(kSwPet, L"陪伴精灵", m_refs.island ? m_refs.island->IsPetEnabled() : cfg.islandPetEnabled);

    // 3. Dock 外观调节
    m_d2dContext->DrawTextW(L"Dock 外观参数（实时生效）", 13, m_secFmt.Get(), D2D1::RectF(24.0f, 168.0f, 400.0f, 190.0f), subBrush.Get());
    auto drawSlider = [&](const D2D1_RECT_F& r, const wchar_t* name, float ratio, const wchar_t* valStr) {
        m_d2dContext->DrawTextW(name, static_cast<UINT32>(wcslen(name)), m_labelFmt.Get(),
                                D2D1::RectF(24.0f, r.top, 122.0f, r.bottom), fgBrush.Get());
        float cy = (r.top + r.bottom) * 0.5f;
        m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left, cy - 3.5f, r.right, cy + 3.5f), 3.5f, 3.5f), trackBrush.Get());
        float fx = r.left + std::clamp(ratio, 0.0f, 1.0f) * (r.right - r.left);
        m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left, cy - 3.5f, std::max(fx, r.left + 7.0f), cy + 3.5f), 3.5f, 3.5f), accentBrush.Get());
        m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(fx, cy), 7.0f, 7.0f), fgBrush.Get());
        m_d2dContext->DrawTextW(valStr, static_cast<UINT32>(wcslen(valStr)), m_labelFmt.Get(),
                                D2D1::RectF(r.right + 12.0f, r.top, kWinW - 18.0f, r.bottom), subBrush.Get());
    };

    wchar_t buf[32]{};
    swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.dockOpacity * 100.0f)));
    drawSlider(kSlOpacity, L"透明度", (cfg.dockOpacity - 0.35f) / 0.65f, buf);

    swprintf_s(buf, L"%.0fpx", cfg.dockCornerRadius);
    drawSlider(kSlRadius, L"圆角半径", (cfg.dockCornerRadius - 8.0f) / 20.0f, buf);

    swprintf_s(buf, L"%.0fpx", cfg.iconSize);
    drawSlider(kSlIconSize, L"图标大小", (cfg.iconSize - 36.0f) / 28.0f, buf);

    swprintf_s(buf, L"%.2fx", cfg.maxScale);
    drawSlider(kSlMaxScale, L"悬停倍率", (cfg.maxScale - 1.15f) / 0.60f, buf);

    // 4. 壁纸引擎
    m_d2dContext->DrawTextW(L"纯原生静态 / 硬件解码动态壁纸", 15, m_secFmt.Get(), D2D1::RectF(24.0f, 338.0f, 400.0f, 360.0f), subBrush.Get());
    auto drawBtn = [&](const D2D1_RECT_F& r, const wchar_t* txt, bool active) {
        m_d2dContext->FillRoundedRectangle(
            D2D1::RoundedRect(r, 10.0f, 10.0f),
            active ? accentBrush.Get() : (PtInRectF(r, m_mouseDipX, m_mouseDipY) ? hoverBrush.Get() : cardBrush.Get()));
        m_d2dContext->DrawTextW(txt, static_cast<UINT32>(wcslen(txt)), m_centerFmt.Get(), r, fgBrush.Get());
    };

    drawBtn(kBtnPickWall, L"选择图片 / 视频...", false);
    drawBtn(kBtnFitFill, L"填充", cfg.wallpaper.fitMode == 0);
    drawBtn(kBtnFitContain, L"适应", cfg.wallpaper.fitMode == 1);
    drawBtn(kBtnFitCenter, L"居中", cfg.wallpaper.fitMode == 2);
    drawBtn(kBtnRestoreWall, L"还原系统原壁纸", false);

    std::wstring wpInfo = cfg.wallpaper.path.empty()
        ? L"当前壁纸：系统默认壁纸"
        : (L"当前壁纸：" + std::filesystem::path(cfg.wallpaper.path).filename().wstring());
    m_d2dContext->DrawTextW(wpInfo.c_str(), static_cast<UINT32>(wpInfo.size()), m_labelFmt.Get(),
                            D2D1::RectF(24.0f, 402.0f, kWinW - 24.0f, 424.0f), subBrush.Get());

    // 5. 系统与配置预设
    m_d2dContext->DrawTextW(L"系统与配置预设   ·   启动台热键：Alt + Space", 25, m_secFmt.Get(),
                            D2D1::RectF(24.0f, 434.0f, kWinW - 24.0f, 456.0f), subBrush.Get());
    drawToggle(kSwHideTaskbar, L"隐藏系统任务栏", cfg.hideSystemTaskbar);
    drawToggle(kSwAutoStart, L"开机自启", DesktopHelper::IsAutoStartEnabled());
    drawToggle(kSwLyrics, L"在线歌词", cfg.onlineLyricsEnabled);

    // 6. AI 额度卡片与主流邮箱绑定（密钥由 Windows DPAPI 加密存入 secrets.dat）
    wchar_t aiBtnTxt[48]{}, mailBtnTxt[48]{};
    swprintf_s(aiBtnTxt, L"+ 添加 AI 额度 (%zu)", cfg.aiAccounts.size());
    swprintf_s(mailBtnTxt, L"+ 绑定邮箱 (%zu)", cfg.mailAccounts.size());
    drawBtn(kBtnAddAi, aiBtnTxt, false);
    drawBtn(kBtnAddMail, mailBtnTxt, false);
    drawBtn(kBtnClearAccounts, L"清空账号", false);

    drawBtn(kBtnExport, L"导出预设", false);
    drawBtn(kBtnImport, L"导入预设", false);
    drawBtn(kBtnRestoreTaskbar, L"强制恢复系统任务栏", false);

    if (!m_statusMsg.empty()) {
        m_d2dContext->DrawTextW(m_statusMsg.c_str(), static_cast<UINT32>(m_statusMsg.size()), m_labelFmt.Get(),
                                D2D1::RectF(24.0f, 592.0f, kWinW - 24.0f, 622.0f), okBrush.Get());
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

void SettingsWindow::HandleSliderDrag(float dipX) {
    if (!m_ctx) {
        return;
    }
    auto& cfg = m_ctx->ConfigMgr().Config();
    if (m_draggingSlider == 1) {
        float t = std::clamp((dipX - kSlOpacity.left) / (kSlOpacity.right - kSlOpacity.left), 0.0f, 1.0f);
        cfg.dockOpacity = 0.35f + t * 0.65f;
    } else if (m_draggingSlider == 2) {
        float t = std::clamp((dipX - kSlRadius.left) / (kSlRadius.right - kSlRadius.left), 0.0f, 1.0f);
        cfg.dockCornerRadius = std::round(8.0f + t * 20.0f);
    } else if (m_draggingSlider == 3) {
        float t = std::clamp((dipX - kSlIconSize.left) / (kSlIconSize.right - kSlIconSize.left), 0.0f, 1.0f);
        cfg.iconSize = std::round(36.0f + t * 28.0f);
    } else if (m_draggingSlider == 4) {
        float t = std::clamp((dipX - kSlMaxScale.left) / (kSlMaxScale.right - kSlMaxScale.left), 0.0f, 1.0f);
        cfg.maxScale = 1.15f + t * 0.60f;
    }
    if (m_refs.dock) {
        m_refs.dock->ApplyAppearanceConfig();
    }
    RenderNow();
}

void SettingsWindow::BrowseWallpaperFile() {
    wchar_t fileBuf[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = m_overlayHwnd;
    ofn.lpstrFilter = L"壁纸图片与视频\0*.jpg;*.jpeg;*.png;*.bmp;*.webp;*.mp4;*.webm;*.mkv;*.mov\0所有文件\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn) && m_refs.wallpaper) {
        m_refs.wallpaper->SetWallpaperPath(fileBuf);
        m_statusMsg = L"已应用新壁纸";
        RenderNow();
    }
}

void SettingsWindow::ExportConfigPreset() {
    if (!m_ctx) {
        return;
    }
    wchar_t fileBuf[MAX_PATH] = L"LiquidGlass-preset.json";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = m_overlayHwnd;
    ofn.lpstrFilter = L"JSON 配置文件\0*.json\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrDefExt = L"json";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR;
    if (GetSaveFileNameW(&ofn)) {
        m_statusMsg = m_ctx->ConfigMgr().ExportToFile(fileBuf) ? L"配置预设已导出" : L"导出失败";
        RenderNow();
    }
}

void SettingsWindow::ImportConfigPreset() {
    if (!m_ctx) {
        return;
    }
    wchar_t fileBuf[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = m_overlayHwnd;
    ofn.lpstrFilter = L"JSON 配置文件\0*.json\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn) && m_ctx->ConfigMgr().ImportFromFile(fileBuf)) {
        const auto& cfg = m_ctx->ConfigMgr().Config();
        if (m_refs.dock) {
            m_refs.dock->SetEnabled(cfg.dockEnabled);
            m_refs.dock->ApplyAppearanceConfig();
        }
        if (m_refs.widgets) {
            m_refs.widgets->SetWidgetEnabled(WidgetManager::WidgetId::Clock, cfg.clockWidget.enabled);
            m_refs.widgets->SetWidgetEnabled(WidgetManager::WidgetId::Music, cfg.musicWidget.enabled);
        }
        if (m_refs.island) {
            m_refs.island->SetEnabled(cfg.islandEnabled);
        }
        if (m_refs.wallpaper) {
            m_refs.wallpaper->SetEnabled(cfg.wallpaper.enabled);
        }
        if (m_refs.statusBar) {
            m_refs.statusBar->SetEnabled(cfg.statusBarEnabled);
        }
        m_statusMsg = L"配置预设已导入并生效";
        RenderNow();
    }
}

void SettingsWindow::HandleClick(float dipX, float dipY) {
    if (!m_ctx) {
        return;
    }
    if (PtInRectF(kCloseBtn, dipX, dipY)) {
        CloseNow();
        return;
    }
    if (PtInRectF(kSwDock, dipX, dipY) && m_refs.dock) {
        m_refs.dock->SetEnabled(!m_refs.dock->IsEnabled());
        RenderNow();
        return;
    }
    if (PtInRectF(kSwClock, dipX, dipY) && m_refs.widgets) {
        bool cur = m_refs.widgets->IsWidgetEnabled(WidgetManager::WidgetId::Clock);
        m_refs.widgets->SetWidgetEnabled(WidgetManager::WidgetId::Clock, !cur);
        RenderNow();
        return;
    }
    if (PtInRectF(kSwMusic, dipX, dipY) && m_refs.widgets) {
        bool cur = m_refs.widgets->IsWidgetEnabled(WidgetManager::WidgetId::Music);
        m_refs.widgets->SetWidgetEnabled(WidgetManager::WidgetId::Music, !cur);
        RenderNow();
        return;
    }
    if (PtInRectF(kSwIsland, dipX, dipY) && m_refs.island) {
        m_refs.island->SetEnabled(!m_refs.island->IsEnabled());
        RenderNow();
        return;
    }
    if (PtInRectF(kSwPet, dipX, dipY) && m_refs.island) {
        m_refs.island->SetPetEnabled(!m_refs.island->IsPetEnabled());
        RenderNow();
        return;
    }
    if (PtInRectF(kSwWall, dipX, dipY) && m_refs.wallpaper) {
        if (!m_refs.wallpaper->IsEnabled() && m_ctx->ConfigMgr().Config().wallpaper.path.empty()) {
            BrowseWallpaperFile();
        } else {
            m_refs.wallpaper->SetEnabled(!m_refs.wallpaper->IsEnabled());
            RenderNow();
        }
        return;
    }
    if (PtInRectF(kBtnPickWall, dipX, dipY)) {
        BrowseWallpaperFile();
        return;
    }
    if (PtInRectF(kBtnFitFill, dipX, dipY) && m_refs.wallpaper) {
        m_refs.wallpaper->SetFitMode(0);
        RenderNow();
        return;
    }
    if (PtInRectF(kBtnFitContain, dipX, dipY) && m_refs.wallpaper) {
        m_refs.wallpaper->SetFitMode(1);
        RenderNow();
        return;
    }
    if (PtInRectF(kBtnFitCenter, dipX, dipY) && m_refs.wallpaper) {
        m_refs.wallpaper->SetFitMode(2);
        RenderNow();
        return;
    }
    if (PtInRectF(kBtnRestoreWall, dipX, dipY) && m_refs.wallpaper) {
        m_refs.wallpaper->RestoreSystemWallpaper();
        m_statusMsg = L"已还原系统原壁纸并释放壁纸引擎资源";
        RenderNow();
        return;
    }
    if (PtInRectF(kSwHideTaskbar, dipX, dipY)) {
        bool next = !m_ctx->ConfigMgr().Config().hideSystemTaskbar;
        m_ctx->SetSystemTaskbarHidden(next);
        m_statusMsg = next ? L"已隐藏原版 Windows 任务栏（退出或关闭将自动恢复）" : L"已恢复原版 Windows 任务栏";
        RenderNow();
        return;
    }
    if (PtInRectF(kBtnRestoreTaskbar, dipX, dipY)) {
        m_ctx->ForceRestoreSystemTaskbar();
        m_statusMsg = L"已强制恢复原版 Windows 任务栏";
        RenderNow();
        return;
    }
    if (PtInRectF(kSwAutoStart, dipX, dipY)) {
        bool next = !DesktopHelper::IsAutoStartEnabled();
        if (DesktopHelper::SetAutoStartEnabled(next)) {
            m_ctx->ConfigMgr().Config().autoStart = next;
            m_ctx->ConfigMgr().Save();
        }
        RenderNow();
        return;
    }
    if (PtInRectF(kSwLyrics, dipX, dipY)) {
        bool next = !m_ctx->ConfigMgr().Config().onlineLyricsEnabled;
        m_ctx->ConfigMgr().Config().onlineLyricsEnabled = next;
        m_ctx->Media().SetOnlineLyricsEnabled(next);
        m_ctx->ConfigMgr().Save();
        RenderNow();
        return;
    }
    if (PtInRectF(kBtnExport, dipX, dipY)) {
        ExportConfigPreset();
        return;
    }
    if (PtInRectF(kBtnImport, dipX, dipY)) {
        ImportConfigPreset();
        return;
    }
    if (PtInRectF(kBtnAddAi, dipX, dipY)) {
        ShowAddAiAccountDialog();
        return;
    }
    if (PtInRectF(kBtnAddMail, dipX, dipY)) {
        ShowAddMailAccountDialog();
        return;
    }
    if (PtInRectF(kBtnClearAccounts, dipX, dipY)) {
        auto& cfg = m_ctx->ConfigMgr().Config();
        for (const auto& a : cfg.aiAccounts) {
            m_ctx->Secrets().RemoveSecret(a.id);
        }
        for (const auto& m : cfg.mailAccounts) {
            m_ctx->Secrets().RemoveSecret(m.id);
        }
        cfg.aiAccounts.clear();
        cfg.mailAccounts.clear();
        m_ctx->ConfigMgr().Save();
        m_ctx->Quota().ReloadConfig();
        m_ctx->Mail().ReloadConfig();
        m_statusMsg = L"已清空所有 AI 与邮箱账号并销毁加密密钥（0 后台网络线程）";
        RenderNow();
        return;
    }
}

namespace {

std::wstring GetControlText(HWND hCtrl) {
    int len = GetWindowTextLengthW(hCtrl);
    if (len <= 0) {
        return {};
    }
    std::wstring buf(static_cast<size_t>(len) + 1, L'\0');
    GetWindowTextW(hCtrl, buf.data(), len + 1);
    buf.resize(static_cast<size_t>(len));
    return buf;
}

struct AiDialogState {
    bool accepted = false;
    AiAccountConfig acc;
    std::wstring secretKey;
    HWND hPreset = nullptr;
    HWND hMode = nullptr;
    HWND hName = nullptr;
    HWND hUrl = nullptr;
    HWND hKey = nullptr;
    HWND hUsed = nullptr;
    HWND hLimit = nullptr;
    HWND hRemain = nullptr;
};

void ApplyAiPreset(AiDialogState* st, int idx) {
    if (!st) {
        return;
    }
    // 0=Claude, 1=Codex/OpenAI, 2=Gemini, 3=Antigravity, 4=DSH, 5=Muse
    switch (idx) {
    case 0: // Claude (本地桥接 / 中转)
        SetWindowTextW(st->hName, L"Claude");
        SendMessageW(st->hMode, CB_SETCURSEL, 2, 0);
        SetWindowTextW(st->hUrl, L"D:\\LiquidGlass\\claude_quota.json");
        SetWindowTextW(st->hUsed, L"used");
        SetWindowTextW(st->hLimit, L"limit");
        SetWindowTextW(st->hRemain, L"remaining");
        break;
    case 1: // Codex / OpenAI
        SetWindowTextW(st->hName, L"Codex / OpenAI");
        SendMessageW(st->hMode, CB_SETCURSEL, 0, 0);
        SetWindowTextW(st->hUrl, L"https://api.openai.com");
        SetWindowTextW(st->hUsed, L"");
        SetWindowTextW(st->hLimit, L"");
        SetWindowTextW(st->hRemain, L"");
        break;
    case 2: // Gemini
        SetWindowTextW(st->hName, L"Gemini");
        SendMessageW(st->hMode, CB_SETCURSEL, 2, 0);
        SetWindowTextW(st->hUrl, L"D:\\LiquidGlass\\gemini_quota.json");
        SetWindowTextW(st->hUsed, L"used");
        SetWindowTextW(st->hLimit, L"limit");
        SetWindowTextW(st->hRemain, L"remaining");
        break;
    case 3: // Antigravity
        SetWindowTextW(st->hName, L"Antigravity");
        SendMessageW(st->hMode, CB_SETCURSEL, 2, 0);
        SetWindowTextW(st->hUrl, L"D:\\LiquidGlass\\antigravity_quota.json");
        SetWindowTextW(st->hUsed, L"used");
        SetWindowTextW(st->hLimit, L"limit");
        SetWindowTextW(st->hRemain, L"remaining");
        break;
    case 4: // DSH
        SetWindowTextW(st->hName, L"DSH");
        SendMessageW(st->hMode, CB_SETCURSEL, 1, 0);
        SetWindowTextW(st->hUrl, L"https://api.example.com/v1/quota");
        SetWindowTextW(st->hUsed, L"data.used");
        SetWindowTextW(st->hLimit, L"data.limit");
        SetWindowTextW(st->hRemain, L"data.remaining");
        break;
    case 5: // Muse
        SetWindowTextW(st->hName, L"Muse");
        SendMessageW(st->hMode, CB_SETCURSEL, 1, 0);
        SetWindowTextW(st->hUrl, L"https://api.example.com/v1/balance");
        SetWindowTextW(st->hUsed, L"data.used");
        SetWindowTextW(st->hLimit, L"data.total");
        SetWindowTextW(st->hRemain, L"data.balance");
        break;
    default:
        break;
    }
}

LRESULT CALLBACK AiDlgProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<AiDialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    if (msg == WM_COMMAND && st) {
        int id = LOWORD(wParam);
        int code = HIWORD(wParam);
        if (id == 101 && code == CBN_SELCHANGE) {
            int sel = static_cast<int>(SendMessageW(st->hPreset, CB_GETCURSEL, 0, 0));
            ApplyAiPreset(st, sel);
            return 0;
        }
        if (id == IDOK) {
            st->acc.name = GetControlText(st->hName);
            st->acc.mode = static_cast<int>(SendMessageW(st->hMode, CB_GETCURSEL, 0, 0));
            st->acc.endpointUrl = GetControlText(st->hUrl);
            st->acc.usedPath = GetControlText(st->hUsed);
            st->acc.limitPath = GetControlText(st->hLimit);
            st->acc.remainPath = GetControlText(st->hRemain);
            st->secretKey = GetControlText(st->hKey);
            st->accepted = !st->acc.name.empty() && !st->acc.endpointUrl.empty();
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == IDCANCEL) {
            DestroyWindow(hwnd);
            return 0;
        }
    }
    if (msg == WM_CLOSE) {
        DestroyWindow(hwnd);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

struct MailDialogState {
    bool accepted = false;
    MailAccountConfig acc;
    std::wstring password;
    HWND hPreset = nullptr;
    HWND hHost = nullptr;
    HWND hEmail = nullptr;
    HWND hPass = nullptr;
    HWND hWeb = nullptr;
};

void ApplyMailPreset(MailDialogState* st, int idx) {
    if (!st) {
        return;
    }
    if (idx == 0) {
        SetWindowTextW(st->hHost, L"imap.qq.com");
        SetWindowTextW(st->hWeb, L"https://mail.qq.com");
        st->acc.label = L"QQ 邮箱";
    } else if (idx == 1) {
        SetWindowTextW(st->hHost, L"imap.gmail.com");
        SetWindowTextW(st->hWeb, L"https://mail.google.com");
        st->acc.label = L"Gmail";
    } else if (idx == 2) {
        SetWindowTextW(st->hHost, L"outlook.office365.com");
        SetWindowTextW(st->hWeb, L"https://outlook.live.com");
        st->acc.label = L"Outlook";
    } else {
        st->acc.label = L"自定义邮箱";
    }
}

LRESULT CALLBACK MailDlgProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<MailDialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    if (msg == WM_COMMAND && st) {
        int id = LOWORD(wParam);
        int code = HIWORD(wParam);
        if (id == 201 && code == CBN_SELCHANGE) {
            int sel = static_cast<int>(SendMessageW(st->hPreset, CB_GETCURSEL, 0, 0));
            ApplyMailPreset(st, sel);
            return 0;
        }
        if (id == IDOK) {
            st->acc.imapHost = GetControlText(st->hHost);
            st->acc.imapPort = 993;
            st->acc.email = GetControlText(st->hEmail);
            st->acc.webmailUrl = GetControlText(st->hWeb);
            st->password = GetControlText(st->hPass);
            if (st->acc.label.empty()) {
                st->acc.label = L"邮箱";
            }
            st->accepted = !st->acc.imapHost.empty() && !st->acc.email.empty() && !st->password.empty();
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == IDCANCEL) {
            DestroyWindow(hwnd);
            return 0;
        }
    }
    if (msg == WM_CLOSE) {
        DestroyWindow(hwnd);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

void SettingsWindow::ShowAddAiAccountDialog() {
    if (!m_ctx) {
        return;
    }
    HINSTANCE hInst = m_ctx->Instance();
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &AiDlgProc;
    wc.hInstance = hInst;
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"LiquidGlassAiDlg";
    RegisterClassExW(&wc);

    AiDialogState st;
    HWND hDlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME | WS_EX_TOPMOST,
        L"LiquidGlassAiDlg",
        L"添加 AI 额度监控卡片（密钥 DPAPI 加密）",
        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        m_posX + 50, m_posY + 60, 440, 355,
        m_overlayHwnd, nullptr, hInst, &st);
    if (!hDlg) {
        return;
    }

    HFONT hFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    auto mkLbl = [&](const wchar_t* t, int y) {
        HWND h = CreateWindowW(L"STATIC", t, WS_CHILD | WS_VISIBLE, 18, y, 100, 22, hDlg, nullptr, hInst, nullptr);
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
    };
    auto mkEdit = [&](int y, DWORD extra = 0) {
        HWND h = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | extra,
                                 124, y - 2, 286, 24, hDlg, nullptr, hInst, nullptr);
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
        return h;
    };

    mkLbl(L"平台预设：", 18);
    st.hPreset = CreateWindowW(L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST, 124, 14, 286, 180,
                               hDlg, reinterpret_cast<HMENU>(101), hInst, nullptr);
    SendMessageW(st.hPreset, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
    for (const wchar_t* p : { L"Claude", L"Codex / OpenAI", L"Gemini", L"Antigravity (反重力)", L"DSH", L"Muse" }) {
        SendMessageW(st.hPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(p));
    }
    SendMessageW(st.hPreset, CB_SETCURSEL, 1, 0);

    mkLbl(L"监控模式：", 52);
    st.hMode = CreateWindowW(L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST, 124, 48, 286, 120,
                             hDlg, nullptr, hInst, nullptr);
    SendMessageW(st.hMode, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
    for (const wchar_t* m : { L"标准 OpenAI 兼容 API", L"自定义 HTTP + JSONPath", L"本地 JSON 文件桥接" }) {
        SendMessageW(st.hMode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(m));
    }

    mkLbl(L"卡片名称：", 86); st.hName = mkEdit(86);
    mkLbl(L"URL / 路径：", 120); st.hUrl = mkEdit(120);
    mkLbl(L"API Key：", 154); st.hKey = mkEdit(154, ES_PASSWORD);
    mkLbl(L"已用 Path：", 188); st.hUsed = mkEdit(188);
    mkLbl(L"总额 Path：", 222); st.hLimit = mkEdit(222);
    mkLbl(L"剩余 Path：", 256); st.hRemain = mkEdit(256);

    ApplyAiPreset(&st, 1);

    HWND hOk = CreateWindowW(L"BUTTON", L"加密保存", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                             230, 290, 86, 28, hDlg, reinterpret_cast<HMENU>(IDOK), hInst, nullptr);
    HWND hCancel = CreateWindowW(L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE,
                                 324, 290, 86, 28, hDlg, reinterpret_cast<HMENU>(IDCANCEL), hInst, nullptr);
    SendMessageW(hOk, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
    SendMessageW(hCancel, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);

    EnableWindow(m_overlayHwnd, FALSE);
    MSG msg{};
    while (IsWindow(hDlg) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    EnableWindow(m_overlayHwnd, TRUE);
    SetForegroundWindow(m_overlayHwnd);

    if (st.accepted) {
        wchar_t idBuf[32]{};
        swprintf_s(idBuf, L"ai_%llu", static_cast<unsigned long long>(GetTickCount64()));
        st.acc.id = idBuf;
        if (!st.secretKey.empty()) {
            m_ctx->Secrets().SetSecret(st.acc.id, st.secretKey);
        }
        m_ctx->ConfigMgr().Config().aiAccounts.push_back(std::move(st.acc));
        m_ctx->ConfigMgr().Save();
        m_ctx->Quota().ReloadConfig();
        m_statusMsg = L"AI 额度卡片已添加（密钥已 DPAPI 加密写入 secrets.dat）";
        RenderNow();
    }
}

void SettingsWindow::ShowAddMailAccountDialog() {
    if (!m_ctx) {
        return;
    }
    HINSTANCE hInst = m_ctx->Instance();
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &MailDlgProc;
    wc.hInstance = hInst;
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"LiquidGlassMailDlg";
    RegisterClassExW(&wc);

    MailDialogState st;
    HWND hDlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME | WS_EX_TOPMOST,
        L"LiquidGlassMailDlg",
        L"绑定邮箱（原生 Schannel TLS 993 · 授权码 DPAPI 加密）",
        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        m_posX + 50, m_posY + 80, 440, 265,
        m_overlayHwnd, nullptr, hInst, &st);
    if (!hDlg) {
        return;
    }

    HFONT hFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    auto mkLbl = [&](const wchar_t* t, int y) {
        HWND h = CreateWindowW(L"STATIC", t, WS_CHILD | WS_VISIBLE, 18, y, 100, 22, hDlg, nullptr, hInst, nullptr);
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
    };
    auto mkEdit = [&](int y, DWORD extra = 0) {
        HWND h = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | extra,
                                 124, y - 2, 286, 24, hDlg, nullptr, hInst, nullptr);
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
        return h;
    };

    mkLbl(L"邮箱服务：", 18);
    st.hPreset = CreateWindowW(L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST, 124, 14, 286, 140,
                               hDlg, reinterpret_cast<HMENU>(201), hInst, nullptr);
    SendMessageW(st.hPreset, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
    for (const wchar_t* p : { L"QQ 邮箱 (imap.qq.com)", L"Gmail (imap.gmail.com)", L"Outlook (office365)", L"自定义 IMAP" }) {
        SendMessageW(st.hPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(p));
    }
    SendMessageW(st.hPreset, CB_SETCURSEL, 0, 0);

    mkLbl(L"IMAP 主机：", 54); st.hHost = mkEdit(54);
    mkLbl(L"邮箱地址：", 88); st.hEmail = mkEdit(88);
    mkLbl(L"授权码/密码：", 122); st.hPass = mkEdit(122, ES_PASSWORD);
    mkLbl(L"网页收件箱：", 156); st.hWeb = mkEdit(156);

    ApplyMailPreset(&st, 0);

    HWND hOk = CreateWindowW(L"BUTTON", L"加密绑定", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                             230, 194, 86, 28, hDlg, reinterpret_cast<HMENU>(IDOK), hInst, nullptr);
    HWND hCancel = CreateWindowW(L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE,
                                 324, 194, 86, 28, hDlg, reinterpret_cast<HMENU>(IDCANCEL), hInst, nullptr);
    SendMessageW(hOk, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
    SendMessageW(hCancel, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);

    EnableWindow(m_overlayHwnd, FALSE);
    MSG msg{};
    while (IsWindow(hDlg) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    EnableWindow(m_overlayHwnd, TRUE);
    SetForegroundWindow(m_overlayHwnd);

    if (st.accepted) {
        wchar_t idBuf[32]{};
        swprintf_s(idBuf, L"mail_%llu", static_cast<unsigned long long>(GetTickCount64()));
        st.acc.id = idBuf;
        m_ctx->Secrets().SetSecret(st.acc.id, st.password);
        m_ctx->ConfigMgr().Config().mailAccounts.push_back(std::move(st.acc));
        m_ctx->ConfigMgr().Save();
        m_ctx->Mail().ReloadConfig();
        m_statusMsg = L"邮箱已绑定（授权码已 DPAPI 加密写入 secrets.dat）";
        RenderNow();
    }
}

LRESULT CALLBACK SettingsWindow::BackdropWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    return GlassBackdrop::HandleBackdropMessage(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK SettingsWindow::OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    SettingsWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<SettingsWindow*>(cs->lpCreateParams);
        if (self) {
            self->m_overlayHwnd = hwnd;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<SettingsWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        return self->HandleMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT SettingsWindow::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_LBUTTONDOWN: {
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        if (PtInRectF(kSlOpacity, dipX, dipY)) {
            m_draggingSlider = 1;
            SetCapture(m_overlayHwnd);
            HandleSliderDrag(dipX);
            return 0;
        }
        if (PtInRectF(kSlRadius, dipX, dipY)) {
            m_draggingSlider = 2;
            SetCapture(m_overlayHwnd);
            HandleSliderDrag(dipX);
            return 0;
        }
        if (PtInRectF(kSlIconSize, dipX, dipY)) {
            m_draggingSlider = 3;
            SetCapture(m_overlayHwnd);
            HandleSliderDrag(dipX);
            return 0;
        }
        if (PtInRectF(kSlMaxScale, dipX, dipY)) {
            m_draggingSlider = 4;
            SetCapture(m_overlayHwnd);
            HandleSliderDrag(dipX);
            return 0;
        }
        if (PtInRectF(kTitleBar, dipX, dipY)) {
            POINT pt{};
            GetCursorPos(&pt);
            m_draggingWindow = true;
            m_dragOffset.x = pt.x - m_posX;
            m_dragOffset.y = pt.y - m_posY;
            SetCapture(m_overlayHwnd);
            return 0;
        }
        return 0;
    }

    case WM_MOUSEMOVE: {
        if (m_draggingWindow) {
            POINT pt{};
            GetCursorPos(&pt);
            m_posX = pt.x - m_dragOffset.x;
            m_posY = pt.y - m_dragOffset.y;
            SyncBounds();
            return 0;
        }
        m_mouseDipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        m_mouseDipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        if (m_draggingSlider != 0) {
            HandleSliderDrag(m_mouseDipX);
        } else {
            RenderNow();
        }
        return 0;
    }

    case WM_LBUTTONUP: {
        if (m_draggingWindow) {
            m_draggingWindow = false;
            ReleaseCapture();
            return 0;
        }
        if (m_draggingSlider != 0) {
            m_draggingSlider = 0;
            ReleaseCapture();
            if (m_ctx) {
                m_ctx->ConfigMgr().Save();
            }
            return 0;
        }
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        HandleClick(dipX, dipY);
        return 0;
    }

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            CloseNow();
            return 0;
        }
        break;

    case WM_CLOSE:
        CloseNow();
        return 0;

    default:
        break;
    }
    return DefWindowProcW(m_overlayHwnd, msg, wParam, lParam);
}

} // namespace lg
