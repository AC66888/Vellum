#include "modules/statusbar/StatusBarModule.h"
#include "core/AppContext.h"
#include "core/GlassBackdrop.h"

#include <dwmapi.h>
#include <shlobj.h>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string>

namespace lg {

namespace {

constexpr wchar_t kTaskbarGlassBgClass[] = L"LiquidGlassTaskbarGlassBg";
constexpr wchar_t kRestoreEventName[] = L"Local\\LiquidGlass_TaskbarTap_Restore_Event";

// 与 TaskbarTap.cpp 保持完全一致
constexpr CLSID kTaskbarTapClsid = {
    0x8f4d2a19, 0x6c3e, 0x4b8f, { 0x9a, 0x21, 0x7e, 0x5c, 0x4d, 0x1b, 0x3f, 0x09 }
};

using InitializeXamlDiagnosticsExFn = HRESULT(WINAPI*)(
    LPCWSTR endPointName,
    DWORD pid,
    LPCWSTR wszDllXamlDiagnostics,
    LPCWSTR wszTAPDllName,
    CLSID tapClsid,
    LPCWSTR wszInitializationData);

void SetTaskbarAccent(HWND hwnd, int accentState, DWORD gradientColor, int accentFlags) {
    if (!hwnd) {
        return;
    }
    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    if (!hUser32) {
        return;
    }
    auto setCompAttr = reinterpret_cast<GlassBackdrop::SetWindowCompositionAttributeFn>(
        GetProcAddress(hUser32, "SetWindowCompositionAttribute"));
    if (!setCompAttr) {
        return;
    }
    GlassBackdrop::ACCENT_POLICY policy{};
    policy.AccentState = accentState;
    policy.AccentFlags = accentFlags;
    policy.GradientColor = gradientColor;
    policy.AnimationId = 0;

    GlassBackdrop::WINDOWCOMPOSITIONATTRIBDATA data{};
    data.Attrib = GlassBackdrop::WCA_ACCENT_POLICY;
    data.pvData = &policy;
    data.cbData = sizeof(policy);
    setCompAttr(hwnd, &data);
}

std::wstring PrepareLiveTapDllPath() {
    wchar_t exePath[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0) {
        return {};
    }
    std::filesystem::path srcDll = std::filesystem::path(exePath).parent_path() / L"TaskbarTap.dll";
    std::error_code ec;
    if (!std::filesystem::exists(srcDll, ec)) {
        return {};
    }

    // 按文件大小与修改时间戳命名热更新副本，避免 explorer.exe 锁定旧版 DLL 导致新版无法生效
    PWSTR localAppData = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) && localAppData) {
        std::filesystem::path liveDir = std::filesystem::path(localAppData) / L"LiquidGlass";
        CoTaskMemFree(localAppData);
        std::filesystem::create_directories(liveDir, ec);

        // 清理未锁定的旧版 TaskbarTap_*.dll
        for (const auto& entry : std::filesystem::directory_iterator(liveDir, ec)) {
            const auto name = entry.path().filename().wstring();
            if (name.rfind(L"TaskbarTap_", 0) == 0 && entry.path().extension() == L".dll") {
                DeleteFileW(entry.path().c_str());
            }
        }

        WIN32_FILE_ATTRIBUTE_DATA fad{};
        unsigned long long stamp = 0;
        if (GetFileAttributesExW(srcDll.c_str(), GetFileExInfoStandard, &fad)) {
            stamp = (static_cast<unsigned long long>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                    fad.ftLastWriteTime.dwLowDateTime;
        }
        wchar_t verName[64]{};
        swprintf_s(verName, L"TaskbarTap_%llx.dll", stamp);
        std::filesystem::path dstDll = liveDir / verName;
        if (!std::filesystem::exists(dstDll, ec)) {
            CopyFileW(srcDll.c_str(), dstDll.c_str(), FALSE);
        }
        if (std::filesystem::exists(dstDll, ec)) {
            return dstDll.wstring();
        }
    }
    return srcDll.wstring();
}

} // namespace

StatusBarModule::~StatusBarModule() {
    Shutdown();
}

bool StatusBarModule::Init(AppContext& ctx) {
    m_ctx = &ctx;
    m_isLightTheme = ctx.IsLightTheme();
    if (ctx.ConfigMgr().Config().statusBarEnabled) {
        SetEnabled(true);
    }
    return true;
}

void StatusBarModule::Shutdown() {
    RestoreSystemTaskbars();
    DestroyGlassBackdrop();
    if (m_restoreEvent) {
        CloseHandle(m_restoreEvent);
        m_restoreEvent = nullptr;
    }
    m_enabled = false;
    m_ctx = nullptr;
}

void StatusBarModule::SetEnabled(bool enabled) {
    if (!m_ctx) {
        return;
    }
    m_ctx->ConfigMgr().Config().statusBarEnabled = enabled;
    m_enabled = enabled;
    if (enabled) {
        if (!m_ctx->ConfigMgr().Config().hideSystemTaskbar) {
            CreateGlassBackdrop();
            ApplyToSystemTaskbars();
        }
    } else {
        RestoreSystemTaskbars();
        DestroyGlassBackdrop();
        m_ctx->TrimProcessMemory();
    }
    m_ctx->ConfigMgr().Save();
}

void StatusBarModule::AttachTaskbarTap(HWND trayHwnd) {
    if (!trayHwnd) {
        return;
    }
    DWORD explorerPid = 0;
    GetWindowThreadProcessId(trayHwnd, &explorerPid);
    if (explorerPid == 0) {
        return;
    }
    if (m_tapAttached && m_tapExplorerPid == explorerPid) {
        return;
    }

    if (!m_restoreEvent) {
        m_restoreEvent = CreateEventW(nullptr, TRUE, FALSE, kRestoreEventName);
    }
    if (m_restoreEvent) {
        ResetEvent(m_restoreEvent);
    }

    std::wstring dllPath = PrepareLiveTapDllPath();
    if (dllPath.empty()) {
        return;
    }

    HMODULE hXaml = LoadLibraryW(L"Windows.UI.Xaml.dll");
    if (!hXaml) {
        return;
    }
    auto initDiag = reinterpret_cast<InitializeXamlDiagnosticsExFn>(
        GetProcAddress(hXaml, "InitializeXamlDiagnosticsEx"));
    if (initDiag) {
        HRESULT hr = initDiag(
            L"VisualDiagConnection1",
            explorerPid,
            L"",
            dllPath.c_str(),
            kTaskbarTapClsid,
            L"");
        if (SUCCEEDED(hr)) {
            m_tapAttached = true;
            m_tapExplorerPid = explorerPid;
        }
    }
    FreeLibrary(hXaml);
}

void StatusBarModule::DetachTaskbarTap() {
    if (m_restoreEvent) {
        SetEvent(m_restoreEvent);
    } else if (HANDLE hEvt = OpenEventW(EVENT_MODIFY_STATE, FALSE, kRestoreEventName)) {
        SetEvent(hEvt);
        CloseHandle(hEvt);
    }
    m_tapAttached = false;
    m_tapExplorerPid = 0;
}

void StatusBarModule::ApplySingleTaskbar(HWND trayHwnd, bool isPrimary) {
    if (!trayHwnd || !IsWindowVisible(trayHwnd)) {
        return;
    }
    RECT rc{};
    if (!GetWindowRect(trayHwnd, &rc)) {
        return;
    }
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w <= 80 || h <= 20) {
        return;
    }

    // 1. 清除可能残留的 GDI 裁剪区域（绝不对 Win11 XAML 任务栏施加 SetWindowRgn，防止 Explorer 线程阻塞）
    SetWindowRgn(trayHwnd, nullptr, TRUE);

    // 2. 移除 Win11 原生顶部灰线并令底层 DWM 保持全透明
    const COLORREF noBorder = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(trayHwnd, DWMWA_BORDER_COLOR, &noBorder, sizeof(noBorder));
    constexpr int kAccentTransparentGradient = 2;
    SetTaskbarAccent(trayHwnd, kAccentTransparentGradient, 0x00000000u, 2);

    // 3. 通过官方 XAML Diagnostics 桥接隐藏 XAML BackgroundFill / BackgroundStroke
    if (isPrimary) {
        AttachTaskbarTap(trayHwnd);

        const float dpi = static_cast<float>(GetDpiForWindow(trayHwnd)) / 96.0f;
        const int insetX = static_cast<int>(std::lround(12.0f * dpi));
        const int insetY = static_cast<int>(std::lround(3.0f * dpi));
        const int pillW = std::max(40, w - insetX * 2);
        const int pillH = std::max(20, h - insetY * 2);
        const int radiusPx = pillH / 2;

        HMONITOR hMon = MonitorFromWindow(trayHwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hMon, &mi)) {
            m_monitorRect = mi.rcMonitor;
        } else {
            m_monitorRect = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
        }

        m_dpiScale = dpi;
        m_pillScreenRect.left = rc.left + insetX;
        m_pillScreenRect.top = rc.top + insetY;
        m_pillScreenRect.right = rc.left + insetX + pillW;
        m_pillScreenRect.bottom = rc.top + insetY + pillH;
        m_pillRadiusDip = static_cast<float>(radiusPx) / dpi;

        SyncAndRenderGlass(trayHwnd);
    }
}

void StatusBarModule::RestoreSingleTaskbar(HWND trayHwnd) {
    if (!trayHwnd) {
        return;
    }
    SetWindowRgn(trayHwnd, nullptr, TRUE);
    SetTaskbarAccent(trayHwnd, GlassBackdrop::ACCENT_DISABLED, 0, 0);
    const COLORREF defBorder = DWMWA_COLOR_DEFAULT;
    DwmSetWindowAttribute(trayHwnd, DWMWA_BORDER_COLOR, &defBorder, sizeof(defBorder));
}

void StatusBarModule::ApplyToSystemTaskbars() {
    if (!m_enabled || !m_ctx) {
        return;
    }
    if (m_ctx->ConfigMgr().Config().hideSystemTaskbar || m_fullscreenHidden) {
        if (m_glassBgHwnd) {
            ShowWindow(m_glassBgHwnd, SW_HIDE);
        }
        return;
    }

    if (HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
        ApplySingleTaskbar(mainTray, true);
    }
    HWND secTray = nullptr;
    while ((secTray = FindWindowExW(nullptr, secTray, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        ApplySingleTaskbar(secTray, false);
    }
}

void StatusBarModule::RestoreSystemTaskbars() {
    DetachTaskbarTap();
    if (HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
        RestoreSingleTaskbar(mainTray);
    }
    HWND secTray = nullptr;
    while ((secTray = FindWindowExW(nullptr, secTray, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        RestoreSingleTaskbar(secTray);
    }
}

bool StatusBarModule::CreateGlassBackdrop() {
    if (!m_ctx || m_glassBgHwnd) {
        return m_glassBgHwnd != nullptr;
    }
    HINSTANCE hInst = m_ctx->Instance();
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &StatusBarModule::GlassBgWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kTaskbarGlassBgClass;
    RegisterClassExW(&wc);

    // 关键：WS_EX_LAYERED | WS_EX_TRANSPARENT 组合可令 Win32k/DWM 跨进程 100% 跳过命中测试，
    // 再配合 Z 序严格位于 Shell_TrayWnd 之后，从架构上杜绝任何鼠标/触控拦截。
    m_glassBgHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT |
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
        kTaskbarGlassBgClass,
        L"LiquidGlassTaskbarGlassBg",
        WS_POPUP,
        0, 0, 100, 40,
        nullptr,
        nullptr,
        hInst,
        this);
    if (!m_glassBgHwnd) {
        return false;
    }
    // 启动后 1.5 秒单次校准（零常驻轮询）
    SetTimer(m_glassBgHwnd, kTimerInitSync, 1500, nullptr);
    return true;
}

void StatusBarModule::DestroyGlassBackdrop() {
    if (m_glassBgHwnd) {
        KillTimer(m_glassBgHwnd, kTimerInitSync);
    }
    ReleaseRenderResources();
    if (m_glassBgHwnd) {
        DestroyWindow(m_glassBgHwnd);
        m_glassBgHwnd = nullptr;
    }
    m_bgW = 0;
    m_bgH = 0;
}

bool StatusBarModule::CreateRenderResources() {
    ReleaseRenderResources();
    if (!m_ctx || !m_glassBgHwnd || m_bgW <= 0 || m_bgH <= 0) {
        return false;
    }
    auto& g = m_ctx->Graphics();
    if (!g.CreateD2DDeviceContext(m_d2dContext) ||
        !g.CreateSwapChainForComposition(static_cast<UINT>(m_bgW), static_cast<UINT>(m_bgH), m_swapChain) ||
        !BindBackBuffer()) {
        return false;
    }
    IDCompositionDesktopDevice* dcomp = g.DCompDevice();
    if (!dcomp ||
        FAILED(dcomp->CreateTargetForHwnd(m_glassBgHwnd, TRUE, &m_dcompTarget)) ||
        FAILED(dcomp->CreateVisual(&m_dcompVisual)) ||
        FAILED(m_dcompVisual->SetContent(m_swapChain.Get())) ||
        FAILED(m_dcompTarget->SetRoot(m_dcompVisual.Get())) ||
        FAILED(dcomp->Commit())) {
        return false;
    }
    return true;
}

void StatusBarModule::ReleaseRenderResources() {
    if (m_d2dContext) {
        m_d2dContext->SetTarget(nullptr);
    }
    m_targetBitmap.Reset();
    m_dcompVisual.Reset();
    m_dcompTarget.Reset();
    m_swapChain.Reset();
    m_d2dContext.Reset();
}

bool StatusBarModule::BindBackBuffer() {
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

void StatusBarModule::SyncAndRenderGlass(HWND trayHwnd) {
    if (!m_glassBgHwnd || !m_ctx || m_fullscreenHidden || !trayHwnd) {
        return;
    }
    const int pillW = m_pillScreenRect.right - m_pillScreenRect.left;
    const int pillH = m_pillScreenRect.bottom - m_pillScreenRect.top;
    if (pillW <= 20 || pillH <= 10) {
        return;
    }

    m_shadowPadPx = static_cast<int>(std::lround(6.0f * m_dpiScale));
    const int winX = m_pillScreenRect.left - m_shadowPadPx;
    const int winY = m_pillScreenRect.top - m_shadowPadPx;
    const int w = pillW + m_shadowPadPx * 2;
    const int h = pillH + m_shadowPadPx * 2;

    bool needRecreate = (!m_swapChain || !m_d2dContext);
    bool sizeChanged = (w != m_bgW || h != m_bgH);
    m_bgW = w;
    m_bgH = h;

    // 紧贴在 Shell_TrayWnd 正下方（Z 序位于 trayHwnd 之后），绝不遮挡原生任务栏图标与点击
    SetWindowPos(
        m_glassBgHwnd,
        trayHwnd,
        winX,
        winY,
        m_bgW,
        m_bgH,
        SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    ShowWindow(m_glassBgHwnd, SW_SHOWNOACTIVATE);

    if (needRecreate) {
        if (!CreateRenderResources()) {
            return;
        }
    } else if (sizeChanged) {
        m_d2dContext->SetTarget(nullptr);
        m_targetBitmap.Reset();
        m_swapChain->ResizeBuffers(2, static_cast<UINT>(m_bgW), static_cast<UINT>(m_bgH), DXGI_FORMAT_B8G8R8A8_UNORM, 0);
        BindBackBuffer();
    }

    using Microsoft::WRL::ComPtr;
    const float padDip = static_cast<float>(m_shadowPadPx) / m_dpiScale;
    const float pillWDip = static_cast<float>(pillW) / m_dpiScale;
    const float pillHDip = static_cast<float>(pillH) / m_dpiScale;
    const D2D1_RECT_F pillLocal = D2D1::RectF(padDip, padDip, padDip + pillWDip, padDip + pillHDip);
    const float rad = std::min(m_pillRadiusDip, pillHDip * 0.5f);

    m_d2dContext->BeginDraw();
    m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
    m_d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    // 1. 柔和外阴影（仅绘制在胶囊外沿，绝不发灰污染玻璃内部通透度）
    for (int i = 0; i < 3; ++i) {
        const float expand = 1.2f + static_cast<float>(i) * 1.4f;
        const float op = 0.09f - static_cast<float>(i) * 0.025f;
        ComPtr<ID2D1SolidColorBrush> shadowBr;
        if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, op), &shadowBr))) {
            D2D1_RECT_F sRect = D2D1::RectF(
                pillLocal.left - expand,
                pillLocal.top - expand + 1.0f,
                pillLocal.right + expand,
                pillLocal.bottom + expand + 1.0f);
            m_d2dContext->DrawRoundedRectangle(
                D2D1::RoundedRect(sRect, rad + expand, rad + expand),
                shadowBr.Get(),
                1.4f);
        }
    }

    // 2. 与 Dock / 启动台同源的苹果级高通透液态玻璃折射表面
    GlassBackdrop::DrawLiquidGlassSurface(
        m_d2dContext.Get(),
        m_ctx->Graphics().D2DFactory(),
        m_ctx->Graphics().BlurredWallpaper(),
        m_monitorRect,
        pillLocal,
        rad,
        static_cast<float>(m_pillScreenRect.left),
        static_cast<float>(m_pillScreenRect.top),
        m_dpiScale,
        1.0f,
        m_isLightTheme,
        false);

    // 3. 差异化液态玻璃棱镜光边（顶部纯白晶莹高光 -> 底部冰蓝微折射）
    D2D1_GRADIENT_STOP rimStops[3]{
        { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, m_isLightTheme ? 0.92f : 0.78f) },
        { 0.5f, D2D1::ColorF(0.84f, 0.93f, 1.0f, 0.28f) },
        { 1.0f, D2D1::ColorF(0.76f, 0.90f, 1.0f, 0.54f) }
    };
    ComPtr<ID2D1GradientStopCollection> rimCol;
    if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(rimStops, 3, &rimCol))) {
        ComPtr<ID2D1LinearGradientBrush> rimBr;
        if (SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(0.0f, pillLocal.top),
                    D2D1::Point2F(0.0f, pillLocal.bottom)),
                rimCol.Get(), &rimBr))) {
            D2D1_ROUNDED_RECT strokeRR = D2D1::RoundedRect(
                D2D1::RectF(pillLocal.left + 0.6f, pillLocal.top + 0.6f, pillLocal.right - 0.6f, pillLocal.bottom - 0.6f),
                std::max(rad - 0.6f, 1.0f),
                std::max(rad - 0.6f, 1.0f));
            m_d2dContext->DrawRoundedRectangle(strokeRR, rimBr.Get(), 1.15f);
        }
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

void StatusBarModule::OnFullscreenChanged(bool isFullscreen) {
    m_fullscreenHidden = isFullscreen;
    if (!m_enabled) {
        return;
    }
    if (isFullscreen) {
        if (m_glassBgHwnd) {
            ShowWindow(m_glassBgHwnd, SW_HIDE);
        }
    } else {
        ApplyToSystemTaskbars();
    }
}

void StatusBarModule::OnDesktopShown() {
    if (m_enabled && !m_fullscreenHidden) {
        ApplyToSystemTaskbars();
    }
}

void StatusBarModule::OnThemeChanged(bool isLightTheme) {
    m_isLightTheme = isLightTheme;
    if (m_enabled) {
        ApplyToSystemTaskbars();
    }
}

void StatusBarModule::OnDisplayChanged() {
    if (m_enabled) {
        ApplyToSystemTaskbars();
    }
}

void StatusBarModule::OnDeviceLost() {
    ReleaseRenderResources();
}

void StatusBarModule::OnDeviceRestored() {
    if (m_enabled && m_glassBgHwnd) {
        if (HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
            SyncAndRenderGlass(mainTray);
        }
    }
}

LRESULT CALLBACK StatusBarModule::GlassBgWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    StatusBarModule* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<StatusBarModule*>(cs->lpCreateParams);
        if (self) {
            self->m_glassBgHwnd = hwnd;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<StatusBarModule*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        return self->HandleGlassBgMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT StatusBarModule::HandleGlassBgMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCHITTEST) {
        return HTTRANSPARENT;
    }
    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }
    if (msg == WM_TIMER && wParam == kTimerInitSync) {
        KillTimer(m_glassBgHwnd, kTimerInitSync);
        if (m_enabled && !m_fullscreenHidden) {
            ApplyToSystemTaskbars();
        }
        return 0;
    }
    return DefWindowProcW(m_glassBgHwnd, msg, wParam, lParam);
}

} // namespace lg
