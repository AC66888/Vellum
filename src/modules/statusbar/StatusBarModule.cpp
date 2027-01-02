#include "modules/statusbar/StatusBarInternal.h"

namespace lg {
using namespace statusbar_internal;

StatusBarModule::~StatusBarModule() {
    Shutdown();
}

bool StatusBarModule::Init(AppContext& ctx) {
    RefreshDpiScale();
    m_ctx = &ctx;
    m_isLightTheme = ctx.IsLightTheme();
    ctx.RegisterTransientPopupCloser(this, [this]() {
        HideDuoQuickPopup();
        HidePreviewWindow();
    });
    ctx.Media().AddListener(this, [this]() {
        if (!m_enabled || !m_barMode) return;
        m_barDirty = true;
        if (m_ctx) m_ctx->RequestFrame();
    });
    ctx.Audio().AddListener(this, [this]() {
        if (!m_enabled || !m_barMode) return;
        m_barDirty = true;
        if (m_duoPopupHwnd && m_duoPopupMode == 1) RenderDuoQuickPopup();
        if (m_ctx) m_ctx->RequestFrame();
    });
    ctx.Brightness().AddListener(this, [this]() {
        if (!m_enabled || !m_barMode) return;
        if (m_duoPopupHwnd && m_duoPopupMode == 1) RenderDuoQuickPopup();
    });
    ctx.RegisterShellWindowListener(this, [this](UINT ev, HWND hwnd) {
        if (!m_enabled || !m_barMode || !m_glassBgHwnd) return;
        if (ev == HSHELL_WINDOWDESTROYED) {
            HandleShellWindowDestroyed(hwnd);
        } else if (ev == HSHELL_WINDOWCREATED) {
            SetTimer(m_glassBgHwnd, kTimerAsyncBarRefresh, 30, nullptr);
        } else if (ev == HSHELL_FLASH || ev == (HSHELL_REDRAW | 0x8000) ||
                   ev == HSHELL_WINDOWACTIVATED || ev == HSHELL_RUDEAPPACTIVATED) {
            m_barDirty = true;
            if (m_ctx) m_ctx->RequestFrame();
        }
    });
    ctx.SetStatusBarTopProvider([this]() -> int {
        if (!m_enabled || !m_barMode || m_fullscreenHidden || !m_glassBgHwnd) return 0;
        return m_bgWinY + static_cast<int>(std::lround(m_leftPillLocal.top * m_dpiScale));
    });
    ctx.RegisterScreenshotYieldHandler(this, [this](HWND shotHwnd) {
        if (!m_glassBgHwnd || m_fullscreenHidden) return;
        if (shotHwnd && IsWindow(shotHwnd)) {
            // 截图期间绝不隐藏 UI（无闪烁），仅将 Z 序让位于截图覆盖窗下方
            SetWindowPos(m_glassBgHwnd, shotHwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            if (m_barHitHwnd) {
                SetWindowPos(m_barHitHwnd, shotHwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
            if (m_duoHitHwnd) {
                SetWindowPos(m_duoHitHwnd, shotHwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
        } else if (m_barMode) {
            SetWindowPos(m_glassBgHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            if (m_barHitHwnd) {
                SetWindowPos(m_barHitHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
            if (m_duoHitHwnd) {
                SetWindowPos(m_duoHitHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
            if (m_previewHwnd && IsWindowVisible(m_previewHwnd)) {
                SetWindowPos(m_previewHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
        }
    });
    if (ctx.ConfigMgr().Config().statusBarEnabled) {
        SetEnabled(true);
    }
    return true;
}

void StatusBarModule::Shutdown() {
    if (m_ctx) {
        m_ctx->Media().RemoveListener(this);
        m_ctx->Audio().RemoveListener(this);
        m_ctx->Brightness().RemoveListener(this);
        m_ctx->SetStatusBarTopProvider(nullptr);
        m_ctx->UnregisterShellWindowListener(this);
        m_ctx->UnregisterTransientPopupCloser(this);
        m_ctx->UnregisterScreenshotYieldHandler(this);
    }
    RestoreSystemTaskbars();
    DestroyGlassBackdrop();
    if (m_restoreEvent) {
        CloseHandle(m_restoreEvent);
        m_restoreEvent = nullptr;
    }
    m_enabled = false;
    // 退出时把原生任务栏恢复原样，避免留下一条透明任务栏
        {
        HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (tray) {
            SetTaskbarAccentState(tray, 0 /*ACCENT_NORMAL*/, 0);
            const int backdropAuto = 0;  // DWMSBT_AUTO
            DwmSetWindowAttribute(tray, 38, &backdropAuto, sizeof(backdropAuto));
        }
    }
    m_ctx = nullptr;
}

void StatusBarModule::SetEnabled(bool enabled) {
    if (!m_ctx) {
        return;
    }
    m_ctx->ConfigMgr().Config().statusBarEnabled = enabled;
    m_enabled = enabled;
    // 只有用户主动隐藏了系统任务栏（= 我们接管整条任务栏）时才建玻璃层。
    // 否则连窗口都不创建：默认状态下这条玻璃曾压在原生任务栏上，
    // 命中穿透不可靠，会出现"点不动、底色在黑白玻璃之间乱跳"。
    const bool takeOver = m_ctx->ConfigMgr().Config().hideSystemTaskbar;
    if (enabled && takeOver) {
        CreateGlassBackdrop();
        ApplyToSystemTaskbars();
    } else {
        RestoreSystemTaskbars();
        DestroyGlassBackdrop();
        m_ctx->TrimProcessMemory();
    }
    m_ctx->ConfigMgr().Save();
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

    // 0. hideSystemTaskbar 打开时真正隐藏原生任务栏窗口。
    // 只做透明化会让 Shell_TrayWnd 的边框和顶边细线继续显示，
    // 那就是胶囊左右两端看到的「半透明深灰矩形框 + 上下直线」。
    if (m_ctx && m_ctx->ConfigMgr().Config().hideSystemTaskbar) {
        // 异步隐藏，绝不阻塞主线程等 explorer 应答
        ShowWindowAsync(trayHwnd, SW_HIDE);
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

        // GetDpiForWindow 作用在 explorer 的 Shell_TrayWnd 上会被当成 96（跨进程窗口拿不到真实 DPI），
        // 于是整套 DIP 换算按 100% 算，而真实是 150%，胶囊和图标整体缩到三分之二。
        // 这里取系统 DPI，并优先用自己窗口的 DPI 做校准。
        UINT dpiRaw = 0;
        if (m_glassBgHwnd) {
            dpiRaw = GetDpiForWindow(m_glassBgHwnd);
        }
        if (dpiRaw == 0 || dpiRaw == 96) {
            // 退化到系统 DPI（150% 缩放下返回 144），足够定位与排布
            dpiRaw = GetDpiForSystem();
        }
        if (dpiRaw == 0) {
            dpiRaw = 96;
        }
        const float dpi = static_cast<float>(dpiRaw) / 96.0f;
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

        m_dpiScale = dpi;   // 兼容旧路径，随后统一由 RefreshDpiScale 覆盖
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
    UpdateBarMode();
    if (m_fullscreenHidden) {
        if (m_glassBgHwnd) {
            ShowWindow(m_glassBgHwnd, SW_HIDE);
        }
        return;
    }

    if (HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
        ApplySingleTaskbar(mainTray, true);
        // 后台异步挂载 TaskbarTap.dll（子类化 WM_COPYDATA 捕获真实后台托盘图标，零主线程阻塞）
        AttachTaskbarTap(mainTray);
        // 自绘接管模式下立刻首帧渲染并置顶，不再苦等定时器（16ms 内首帧呈现）
        if (m_barMode && m_glassBgHwnd) {
            SyncAndRenderGlass(mainTray);
        }
    } else if (m_barMode && m_glassBgHwnd) {
        SyncAndRenderGlass(nullptr);
    }
    if (m_ctx->ConfigMgr().Config().hideSecondaryTaskbars) {
        HWND secTray = nullptr;
        while ((secTray = FindWindowExW(nullptr, secTray, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
            ApplySingleTaskbar(secTray, false);
        }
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
    // 窗口建好后才能拿到 per-monitor DPI，Init 时窗口还不存在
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

    // 纯渲染窗：WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT（严禁调 SetLayeredWindowAttributes），实现 100% 跨进程鼠标穿透
    m_glassBgHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT |
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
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
    ApplyFramelessDwmAttributes(m_glassBgHwnd);
    m_ctx->ApplyCaptureAffinity(m_glassBgHwnd);

    // 三岛精准碰撞窗：WS_EX_LAYERED + alpha=1（肉眼全透且 100% 接收点击）+ 三岛圆角并集 SetWindowRgn
    if (!m_barHitHwnd) {
        WNDCLASSEXW bhc{};
        bhc.cbSize = sizeof(bhc);
        bhc.lpfnWndProc = &StatusBarModule::BarHitWndProc;
        bhc.hInstance = hInst;
        bhc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        bhc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        bhc.lpszClassName = L"LiquidGlassStatusBarHit";
        RegisterClassExW(&bhc);
        m_barHitHwnd = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
            L"LiquidGlassStatusBarHit", L"", WS_POPUP,
            0, 0, 100, 40,
            nullptr, nullptr, hInst, this);
        if (m_barHitHwnd) {
            SetLayeredWindowAttributes(m_barHitHwnd, 0, 1, LWA_ALPHA);
        }
    }
    // 30ms 后触发后台硬件初始化与增量任务栏同步，确保 UI 首帧在 <16ms 内呈现
    SetTimer(m_glassBgHwnd, kTimerInitSync, 30, nullptr);
    // 自绘任务栏的走时与图标刷新，只在自绘模式真正跑起来时才需要
    m_barRefreshTick = GetTickCount64();
    // ===== 独立命中窗口：玻璃层是 WS_EX_TRANSPARENT，收不到任何鼠标消息，
    // 所以中岛点击交给一个只覆盖中岛区域、alpha=1 的隐形顶层窗口接管。
    if (!m_duoHitHwnd) {
        WNDCLASSEXW hc{};
        hc.cbSize = sizeof(hc);
        hc.lpfnWndProc = &StatusBarModule::DuoHitWndProc;
        hc.hInstance = hInst;
        hc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        hc.lpszClassName = L"LiquidGlassDuoHit";
        RegisterClassExW(&hc);
        m_duoHitHwnd = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
            L"LiquidGlassDuoHit", L"", WS_POPUP,
            0, 0, 78, 78,
            nullptr, nullptr, hInst, this);
        if (m_duoHitHwnd) {
            // alpha=1 肉眼不可见，但完整拦截鼠标；首帧就绪后再显示，防止空白期误拦截
            SetLayeredWindowAttributes(m_duoHitHwnd, 0, 1, LWA_ALPHA);
        }
    }
    SetTimer(m_glassBgHwnd, kTimerBarTick, 1000, nullptr);
    SetTimer(m_glassBgHwnd, kTimerAutoHidePoll, 120, nullptr);
    // 严禁在 UI 首帧前同步初始化 Core Audio / DDC/CI 亮度，延后到 kTimerInitSync 异步完成
    m_deferredHwInitDone = false;
    m_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    RefreshDpiScale();
    m_ctx->LogStartupMilestone("StatusBar_CreateBackdrop");
    return true;
}

void StatusBarModule::DestroyGlassBackdrop() {
    m_fullscreenWinPinned = false;
    if (m_fullscreenKeyHook) {
        UnhookWindowsHookEx(m_fullscreenKeyHook);
        m_fullscreenKeyHook = nullptr;
    }
    if (m_fullscreenDismissMouseHook) {
        UnhookWindowsHookEx(m_fullscreenDismissMouseHook);
        m_fullscreenDismissMouseHook = nullptr;
    }
    m_firstFrameReady = false;
    m_duoAnimating = false;
    m_duoAnimSettled = false;
    m_trackingLeave = false;
    m_duoLeaveAt = 0;
    m_isDraggingBarItem = false;
    m_dragItemIdx = -1;
    HideDuoQuickPopup();
    HideAeroPeek();
    HidePreviewWindow();
    UnregisterAppBar();
    DesktopHelper::EndTempTrayAccess();
    if (m_glassBgHwnd) {
        KillTimer(m_glassBgHwnd, kTimerInitSync);
        KillTimer(m_glassBgHwnd, kTimerBarTick);
        KillTimer(m_glassBgHwnd, kTimerIslandAnim);
        KillTimer(m_glassBgHwnd, kTimerDuoAnim);
        KillTimer(m_glassBgHwnd, kTimerDuoAutoCollapse);
        KillTimer(m_glassBgHwnd, kTimerDuoHoverGuard);
        KillTimer(m_glassBgHwnd, kTimerTrayOverflowCleanup);
        KillTimer(m_glassBgHwnd, kTimerPreviewShow);
        KillTimer(m_glassBgHwnd, kTimerPreviewHide);
        KillTimer(m_glassBgHwnd, kTimerPreviewGuard);
        KillTimer(m_glassBgHwnd, kTimerPeekShow);
        KillTimer(m_glassBgHwnd, kTimerAsyncBarRefresh);
        KillTimer(m_glassBgHwnd, kTimerPwaIconRecheck);
        KillTimer(m_glassBgHwnd, kTimerAutoHidePoll);
    }
    if (m_duoHitHwnd) {
        DestroyWindow(m_duoHitHwnd);
        m_duoHitHwnd = nullptr;
    }
    m_barHitDcompTarget.Reset();
    if (m_barHitHwnd) {
        DestroyWindow(m_barHitHwnd);
        m_barHitHwnd = nullptr;
    }
    DestroyPreviewResources();
    m_lastBarHitX = m_lastBarHitY = m_lastBarHitW = m_lastBarHitH = 0;
    m_lastLeftPillPx = {};
    m_lastDuoPillPx = {};
    m_lastClockPillPx = {};
    m_lastDuoHitX = 0;
    m_lastDuoHitY = 0;
    m_lastDuoHitW = 0;
    m_lastDuoHitH = 0;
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

void StatusBarModule::RequestLensRedraw() {
    m_barDirty = true;
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

bool StatusBarModule::EnsureLensTargets(UINT widthPx, UINT heightPx) {
    if (!m_ctx || !m_d2dContext || widthPx == 0 || heightPx == 0) {
        return false;
    }
    if (m_baseBarTex && m_blurredBackdropTex && m_lensTargetW == widthPx && m_lensTargetH == heightPx) {
        return true;
    }
    ReleaseLensTargets();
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

    const float dpi = 96.0f * m_dpiScale;
    D2D1_BITMAP_PROPERTIES1 targetProps = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi, dpi);
    D2D1_BITMAP_PROPERTIES1 sampleProps = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi, dpi);

    Microsoft::WRL::ComPtr<IDXGISurface> baseSurf, blurSurf;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &m_baseBarTex)) ||
        FAILED(dev->CreateShaderResourceView(m_baseBarTex.Get(), nullptr, &m_baseBarSRV)) ||
        FAILED(m_baseBarTex.As(&baseSurf)) ||
        FAILED(m_d2dContext->CreateBitmapFromDxgiSurface(baseSurf.Get(), &targetProps, &m_baseBarD2dBmp))) {
        ReleaseLensTargets();
        return false;
    }
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &m_blurredBackdropTex)) ||
        FAILED(dev->CreateRenderTargetView(m_blurredBackdropTex.Get(), nullptr, &m_blurredBackdropRTV)) ||
        FAILED(m_blurredBackdropTex.As(&blurSurf)) ||
        FAILED(m_d2dContext->CreateBitmapFromDxgiSurface(blurSurf.Get(), &sampleProps, &m_blurredBackdropD2dBmp))) {
        ReleaseLensTargets();
        return false;
    }

    m_lensTargetW = widthPx;
    m_lensTargetH = heightPx;
    return true;
}

void StatusBarModule::ReleaseLensTargets() {
    if (m_d2dContext) {
        m_d2dContext->SetTarget(nullptr);
    }
    m_blurredBackdropD2dBmp.Reset();
    m_blurredBackdropRTV.Reset();
    m_blurredBackdropTex.Reset();
    m_baseBarD2dBmp.Reset();
    m_baseBarSRV.Reset();
    m_baseBarTex.Reset();
    m_lensTargetW = 0;
    m_lensTargetH = 0;
}

void StatusBarModule::ReleaseRenderResources() {
    m_backdropCapture.Shutdown();
    m_lensEffect.Shutdown();
    ReleaseLensTargets();
    // 设备丢失时必须清空所有跨设备 D2D 图标位图，避免恢复后提交旧设备资源触发 D2DERR_WRONG_RESOURCE_DOMAIN
    for (auto& it : m_barItems) {
        it.icon.Reset();
    }
    if (m_d2dContext) {
        m_d2dContext->SetTarget(nullptr);
    }
    m_swapChainRTV.Reset();
    m_targetBitmap.Reset();
    m_dcompVisual.Reset();
    m_dcompTarget.Reset();
    m_swapChain.Reset();
    m_d2dContext.Reset();
}

bool StatusBarModule::BindBackBuffer() {
    if (!m_swapChain || !m_d2dContext || !m_ctx) {
        return false;
    }
    m_d2dContext->SetTarget(nullptr);
    m_targetBitmap.Reset();
    m_swapChainRTV.Reset();
    Microsoft::WRL::ComPtr<IDXGISurface> surface;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> backBufTex;
    if (FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&surface))) ||
        FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBufTex)))) {
        return false;
    }
    if (ID3D11Device* dev = m_ctx->Graphics().D3DDevice()) {
        dev->CreateRenderTargetView(backBufTex.Get(), nullptr, &m_swapChainRTV);
        if (!m_lensEffect.IsActive() && m_lensTargetW == 0) {
            m_lensEffect.Initialize(dev);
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

void StatusBarModule::UpdateBarMode() {
    const bool want = m_ctx && m_ctx->ConfigMgr().Config().hideSystemTaskbar;
    if (want == m_barMode) {
        return;
    }
    m_barMode = want;
    m_hoverItem = -1;
    if (m_glassBgHwnd) {
        // 自绘模式下玻璃层就是任务栏本体，必须在最上层并且接收鼠标；
        // 非自绘模式立刻退回"贴在任务栏下方、纯背景"的姿态，绝不挡原生点击。
        SetWindowPos(
            m_glassBgHwnd,
            m_barMode ? HWND_TOPMOST : HWND_BOTTOM,
            0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        if (!m_barMode) {
            HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
            if (tray) {
                SetWindowPos(m_glassBgHwnd, tray, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
        }
    }
    if (m_barMode) {
        RegisterAppBar();
        if (m_firstFrameReady) {
            TriggerAsyncBarRefresh();
        }
        SyncBarHitWindow(true);
        if (m_barHitHwnd && m_glassBgHwnd) {
            SetWindowPos(m_barHitHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            SetWindowPos(m_glassBgHwnd, m_barHitHwnd, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            if (m_duoHitHwnd && IsWindowVisible(m_duoHitHwnd)) {
                SetWindowPos(m_duoHitHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
            ClickAuditLog::Instance().LogWindowState("StatusBarRenderHwnd", m_glassBgHwnd);
            ClickAuditLog::Instance().LogWindowState("StatusBarHitHwnd", m_barHitHwnd);
        }
    } else {
        if (m_barHitHwnd) {
            ShowWindow(m_barHitHwnd, SW_HIDE);
        }
        UnregisterAppBar();
        m_barItems.clear();
    }
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

void StatusBarModule::RefreshDpiScale() {
    // 严格读取主显示器 Effective DPI，消除多屏异 DPI 时被副屏前台窗误缩放的缺陷
    UINT dpiRaw = 0;
    HMONITOR primaryMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    UINT dpiX = 0;
    UINT dpiY = 0;
    if (primaryMon && SUCCEEDED(GetDpiForMonitor(primaryMon, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) && dpiX >= 72) {
        dpiRaw = dpiX;
    } else if (m_glassBgHwnd) {
        dpiRaw = GetDpiForWindow(m_glassBgHwnd);
    }
    if (dpiRaw < 72) {
        dpiRaw = GetDpiForSystem();
    }
    if (dpiRaw < 72) {
        dpiRaw = 96;
    }
    m_dpiScale = static_cast<float>(dpiRaw) / 96.0f;
    m_realDpiRaw = dpiRaw;
}

LRESULT CALLBACK StatusBarModule::BarHitWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    StatusBarModule* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<StatusBarModule*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self) {
            self->m_barHitHwnd = hwnd;
        }
    } else {
        self = reinterpret_cast<StatusBarModule*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        auto remapMouseLParam = [&](LPARAM lp) -> LPARAM {
            if (!self->m_glassBgHwnd) return lp;
            POINT sp{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ClientToScreen(hwnd, &sp);
            ScreenToClient(self->m_glassBgHwnd, &sp);
            return MAKELPARAM(static_cast<short>(sp.x), static_cast<short>(sp.y));
        };
        switch (msg) {
        case WM_NCHITTEST:
            return HTCLIENT;
        case WM_ERASEBKGND: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            FillRect(hdc, &rc, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            return 1;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            FillRect(hdc, &ps.rcPaint, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_LBUTTONDOWN: {
            const LPARAM mapped = remapMouseLParam(lParam);
            ClickAuditLog::Instance().Log("HIT", "StatusBarHit WM_LBUTTONDOWN pt=(%d,%d) cap=0x%p",
                                          GET_X_LPARAM(mapped), GET_Y_LPARAM(mapped), static_cast<void*>(GetCapture()));
            return self->HandleGlassBgMessage(msg, wParam, mapped);
        }
        case WM_RBUTTONUP: {
            const LPARAM mapped = remapMouseLParam(lParam);
            ClickAuditLog::Instance().Log("HIT", "StatusBarHit WM_RBUTTONUP pt=(%d,%d)",
                                          GET_X_LPARAM(mapped), GET_Y_LPARAM(mapped));
            return self->HandleGlassBgMessage(msg, wParam, mapped);
        }
        case WM_MOUSEMOVE:
        case WM_LBUTTONUP:
        case WM_RBUTTONDOWN:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
            return self->HandleGlassBgMessage(msg, wParam, remapMouseLParam(lParam));
        case WM_CONTEXTMENU:
        case WM_MOUSELEAVE:
        case WM_MOUSEWHEEL:
        case WM_CANCELMODE:
        case WM_KILLFOCUS:
        case WM_CAPTURECHANGED:
            return self->HandleGlassBgMessage(msg, wParam, lParam);
        default:
            break;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void StatusBarModule::SyncBarHitWindow(bool force) {
    if (!m_barHitHwnd) {
        return;
    }
    if (!m_barMode || m_fullscreenHidden || m_bgW <= 0 || m_bgH <= 0) {
        if (IsWindowVisible(m_barHitHwnd)) {
            ShowWindow(m_barHitHwnd, SW_HIDE);
        }
        return;
    }

    auto toPxRect = [&](const D2D1_RECT_F& r) -> RECT {
        return RECT{
            static_cast<LONG>(std::floor(r.left * m_dpiScale)),
            static_cast<LONG>(std::floor(r.top * m_dpiScale)),
            static_cast<LONG>(std::ceil(r.right * m_dpiScale)),
            static_cast<LONG>(std::ceil(r.bottom * m_dpiScale))
        };
    };
    const bool isUnified = m_ctx && m_ctx->ConfigMgr().Config().unifiedBarMode;
    const RECT lp = isUnified ? toPxRect(m_unifiedPillLocal) : toPxRect(m_leftPillLocal);
    const RECT dp = isUnified ? RECT{ 0, 0, 0, 0 } : toPxRect(m_duoPillLocal);
    const RECT cp = isUnified ? RECT{ 0, 0, 0, 0 } : toPxRect(m_clockPillLocal);

    auto eqRect = [](const RECT& a, const RECT& b) {
        return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
    };

    const bool posChanged = force ||
        (m_bgWinX != m_lastBarHitX || m_bgWinY != m_lastBarHitY || m_bgW != m_lastBarHitW || m_bgH != m_lastBarHitH);
    const bool rgnChanged = force ||
        !eqRect(lp, m_lastLeftPillPx) || !eqRect(dp, m_lastDuoPillPx) || !eqRect(cp, m_lastClockPillPx);

    if (!posChanged && !rgnChanged) {
        return;
    }

    if (posChanged) {
        m_lastBarHitX = m_bgWinX;
        m_lastBarHitY = m_bgWinY;
        m_lastBarHitW = m_bgW;
        m_lastBarHitH = m_bgH;
        // 仅同步几何与可见性，使用 SWP_NOZORDER 绝不抢占预览小窗或中岛浮窗的顶层 Z 序
        SetWindowPos(m_barHitHwnd, nullptr, m_bgWinX, m_bgWinY, m_bgW, m_bgH,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
    }

    if (rgnChanged) {
        m_lastLeftPillPx = lp;
        m_lastDuoPillPx = dp;
        m_lastClockPillPx = cp;

        const int radPx = std::max(1, static_cast<int>(std::lround(26.0f * m_dpiScale)));
        HRGN combined = CreateRectRgn(0, 0, 0, 0);
        auto addPill = [&](const RECT& pr) {
            if (pr.right > pr.left && pr.bottom > pr.top) {
                HRGN r = CreateRoundRectRgn(pr.left, pr.top, pr.right + 1, pr.bottom + 1, radPx * 2, radPx * 2);
                if (r) {
                    CombineRgn(combined, combined, r, RGN_OR);
                    DeleteObject(r);
                }
            }
        };
        addPill(lp);
        addPill(dp);
        addPill(cp);
        if (combined) {
            if (!SetWindowRgn(m_barHitHwnd, combined, TRUE)) {
                DeleteObject(combined);
            }
        }
        if (m_glassBgHwnd && !(m_ctx && m_ctx->ActiveScreenshotOverlay() != nullptr)) {
            if (!IsWindowVisible(m_glassBgHwnd)) {
                ShowWindow(m_glassBgHwnd, SW_SHOWNOACTIVATE);
            }
            SetWindowPos(m_glassBgHwnd, m_barHitHwnd, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
        static bool s_loggedActive = false;
        if (!s_loggedActive && IsWindowVisible(m_barHitHwnd)) {
            s_loggedActive = true;
            ClickAuditLog::Instance().LogWindowState("StatusBarRender_Live", m_glassBgHwnd);
            ClickAuditLog::Instance().LogWindowState("StatusBarHit_Live", m_barHitHwnd);
        }
    }
}

LRESULT StatusBarModule::HandleGlassBgMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_DPICHANGED) {
        RefreshDpiScale();
        if (m_d2dContext) {
            const float dpi = 96.0f * m_dpiScale;
            m_d2dContext->SetDpi(dpi, dpi);
        }
        OnDisplayChanged();
        return 0;
    }
    if (m_msgTaskbarCreated != 0 && msg == m_msgTaskbarCreated) {
        // explorer.exe 重启后自动重新挂载 TaskbarTap.dll，保持托盘与消息提醒不断联
        m_tapAttached = false;
        m_tapExplorerPid = 0;
        if (m_enabled && !m_fullscreenHidden) {
            ApplyToSystemTaskbars();
        }
        return 0;
    }
    if (msg == kMsgFullscreenWinSummon) {
        if (m_enabled && (m_fullscreenHidden || m_fullscreenWinPinned)) {
            m_fullscreenWinPinned = true;
            m_fullscreenHidden = false;
            m_pendingFullscreenHide = false;
            if (m_glassBgHwnd) {
                ShowWindow(m_glassBgHwnd, SW_SHOWNOACTIVATE);
                SetWindowPos(m_glassBgHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
            if (m_duoHitHwnd) {
                ShowWindow(m_duoHitHwnd, SW_SHOWNOACTIVATE);
                SetWindowPos(m_duoHitHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
            RenderBarFrame();
            UpdateFullscreenHooks();
        }
        return 0;
    }
    if (msg == kMsgFullscreenWinDismiss) {
        if (m_fullscreenWinPinned) {
            m_fullscreenWinPinned = false;
            UpdateFullscreenHooks();
            if (m_ctx && m_ctx->IsFullscreen()) {
                OnFullscreenChanged(true);
            }
        }
        return 0;
    }
    if (msg == kMsgCloseDuoPopup) {
        HideDuoQuickPopup();
        return 0;
    }
    if (msg == kMsgAppBarNotify) {
        if (wParam == ABN_POSCHANGED && m_barMode) {
            RegisterAppBar();
        } else if (wParam == ABN_FULLSCREENAPP) {
            const bool entering = (lParam != 0);
            if (entering) {
                // 沿用截图防误判：排除分层/工具覆盖层，绝不因截图遮罩触发隐藏
                HWND fg = GetForegroundWindow();
                const LONG_PTR ex = fg ? GetWindowLongPtrW(fg, GWL_EXSTYLE) : 0;
                if (fg && (ex & (WS_EX_LAYERED | WS_EX_TOOLWINDOW)) == 0) {
                    OnFullscreenChanged(true);
                }
            } else {
                OnFullscreenChanged(false);
            }
        }
        return 0;
    }
    if (msg == kMsgAudioChanged) {
        if (m_ctx) m_ctx->Audio().SyncFromEndpoint();
        m_barDirty = true;
        if (m_duoPopupHwnd && m_duoPopupMode == 1) {
            RenderDuoQuickPopup();
        }
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
        return 0;
    }
    if (msg == kMsgBrightnessChanged) {
        if (m_duoPopupHwnd && m_duoPopupMode == 1) {
            RenderDuoQuickPopup();
        }
        m_barDirty = true;
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
        return 0;
    }
    if (msg == WM_LBUTTONDOWN) {
        const float mxDip = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        const float myDip = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        if (PointInDuoIsland(mxDip, myDip)) {
            HandleDuoSlotClick(mxDip - m_duoPillLocal.left);
            return 0;
        }
        if (m_duoTargetExpanded) {
            StartDuoAnimation(false);
        }
        if (m_barMode) {
            m_barDragCommitted = false;
            m_dragDownX = mxDip;
            m_dragDownY = myDip;
            const int hit = HitTestBarItem(mxDip, myDip);
            // 索引 0 为开始按钮，锁定不可拖动
            if (hit > 0 && hit < static_cast<int>(m_barItems.size()) &&
                !m_barItems[hit].isStart && !m_barItems[hit].onRightSide) {
                m_dragItemIdx = hit;
                m_dragCursorX = mxDip;
                m_isDraggingBarItem = false;
                // 普通点击绝不调用 SetCapture，仅确认进入拖拽后再按需捕获，彻底消除泄露
                return 0;
            }
        }
    }
    if (msg == WM_QUERYENDSESSION || msg == WM_ENDSESSION) {
        // 关机/注销/崩溃兜底：先释放 AppBar 工作区，再把原生任务栏放回来
        UnregisterAppBar();
        if (HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
            ShowWindow(tray, SW_SHOW);
            SetWindowPos(tray, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            SetWindowPos(tray, HWND_NOTOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        return 0;
    }
    if (msg == WM_ACTIVATE) {
        if (LOWORD(wParam) == WA_INACTIVE && m_duoTargetExpanded &&
            !IsAnyDuoFlyoutOpen() && m_duoPopupDragSlider == 0) {
            StartDuoAnimation(false);
        }
    }
    if (msg == WM_NCHITTEST) {
        // 纯渲染窗永远穿透，三岛交互全部由上层 m_barHitHwnd / m_duoHitHwnd 接收
        return HTTRANSPARENT;
    }
    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }
    if (m_barMode) {
        switch (msg) {
        case WM_MOUSEMOVE: {
            const float dpi = m_dpiScale > 0.0f ? m_dpiScale : 1.0f;
            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / dpi;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / dpi;

            // 左岛拖拽排序逻辑（保护索引 0 开始按钮，任意方向移动 >= 5 DIP 锁定 m_barDragCommitted，松手绝不打开应用）
            if (m_dragItemIdx > 0 && (wParam & MK_LBUTTON) != 0) {
                const float ddx = dipX - m_dragDownX;
                const float ddy = dipY - m_dragDownY;
                if (!m_isDraggingBarItem && (ddx * ddx + ddy * ddy >= 25.0f)) {
                    m_isDraggingBarItem = true;
                    m_barDragCommitted = true;
                    KillTimer(m_glassBgHwnd, kTimerPreviewShow);
                    HidePreviewWindow();
                    SetCapture(m_barHitHwnd ? m_barHitHwnd : m_glassBgHwnd);
                }
                if (m_isDraggingBarItem && m_dragItemIdx < static_cast<int>(m_barItems.size())) {
                    m_dragCursorX = std::clamp(dipX, m_leftPillLocal.left + 54.0f, m_leftPillLocal.right - 20.0f);
                    const float slotPitch = m_barItemSizeDip + 8.0f;
                    // while 连续跨槽交换（严格禁止越过索引 0 的开始按钮）
                    while (m_dragItemIdx > 1 && !m_barItems[m_dragItemIdx - 1].isStart && !m_barItems[m_dragItemIdx - 1].onRightSide) {
                        const float leftCx = (m_barItems[m_dragItemIdx - 1].rect.left + m_barItems[m_dragItemIdx - 1].rect.right) * 0.5f;
                        if (m_dragCursorX < leftCx) {
                            std::swap(m_barItems[m_dragItemIdx], m_barItems[m_dragItemIdx - 1]);
                            if (m_itemOffsetX.size() == m_barItems.size()) {
                                m_itemOffsetX[m_dragItemIdx] = -slotPitch;
                            }
                            --m_dragItemIdx;
                        } else {
                            break;
                        }
                    }
                    while (m_dragItemIdx + 1 < static_cast<int>(m_barItems.size()) && !m_barItems[m_dragItemIdx + 1].onRightSide) {
                        const float rightCx = (m_barItems[m_dragItemIdx + 1].rect.left + m_barItems[m_dragItemIdx + 1].rect.right) * 0.5f;
                        if (m_dragCursorX > rightCx) {
                            std::swap(m_barItems[m_dragItemIdx], m_barItems[m_dragItemIdx + 1]);
                            if (m_itemOffsetX.size() == m_barItems.size()) {
                                m_itemOffsetX[m_dragItemIdx] = slotPitch;
                            }
                            ++m_dragItemIdx;
                        } else {
                            break;
                        }
                    }
                    m_barDirty = true;
                    if (m_ctx) {
                        m_ctx->RequestFrame();
                    }
                    return 0;
                }
            }

            const int hit = HitTestBarItem(dipX, dipY);
            if (m_ctx && m_ctx->ConfigMgr().Config().unifiedBarMode) {
                auto ptIn = [](const D2D1_RECT_F& r, float x, float y) {
                    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
                };
                int nextZone = 0;
                int nextDuoSlot = -1;
                if (ptIn(m_searchPillLocal, dipX, dipY)) nextZone = 1;
                else if (ptIn(m_mediaPrevLocal, dipX, dipY)) nextZone = 2;
                else if (ptIn(m_mediaPlayLocal, dipX, dipY)) nextZone = 3;
                else if (ptIn(m_mediaNextLocal, dipX, dipY)) nextZone = 4;
                else if (ptIn(m_duoPillLocal, dipX, dipY)) {
                    const float duoW = std::max(1.0f, m_duoPillLocal.right - m_duoPillLocal.left);
                    nextDuoSlot = std::clamp(static_cast<int>((dipX - m_duoPillLocal.left) / (duoW / 6.0f)), 0, 5);
                } else if (ptIn(m_clockPillLocal, dipX, dipY)) nextZone = 7;
                if (nextZone != m_unifiedHoverZone || nextDuoSlot != m_duoHoverSlot) {
                    m_unifiedHoverZone = nextZone;
                    m_duoHoverSlot = nextDuoSlot;
                    m_barDirty = true;
                    m_ctx->RequestFrame();
                }
            }
            if (hit != m_hoverItem) {
                m_hoverItem = hit;
                m_barDirty = true;
                if (m_ctx) {
                    m_ctx->RequestFrame();
                }
                // 交由全局单例 WindowPreviewPopup 处理 120ms 弹出 / 60ms 切换防抖与 250ms 跨隙宽容
                KillTimer(m_glassBgHwnd, kTimerPreviewShow);
                KillTimer(m_glassBgHwnd, kTimerPreviewHide);
                if (hit > 0 && hit < static_cast<int>(m_barItems.size()) &&
                    !m_barItems[hit].onRightSide && !m_barItems[hit].windows.empty()) {
                    m_pendingPreviewIdx = hit;
                    ShowPreviewForItem(hit);
                } else {
                    m_pendingPreviewIdx = -1;
                    if (m_ctx) {
                        m_ctx->Preview().RequestHideDelayed(this, 250);
                    }
                }
            }
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = m_barHitHwnd ? m_barHitHwnd : m_glassBgHwnd;
            TrackMouseEvent(&tme);
            return 0;
        }
        case WM_MOUSELEAVE:
            if (m_hoverItem != -1 || m_unifiedHoverZone != 0 || m_duoHoverSlot != -1) {
                m_hoverItem = -1;
                m_unifiedHoverZone = 0;
                m_duoHoverSlot = -1;
                m_barDirty = true;
            }
            KillTimer(m_glassBgHwnd, kTimerPreviewShow);
            KillTimer(m_glassBgHwnd, kTimerPreviewHide);
            m_pendingPreviewIdx = -1;
            if (m_ctx) {
                m_ctx->Preview().RequestHideDelayed(this, 250);
            }
            if (m_ctx) {
                m_ctx->RequestFrame();
            }
            return 0;
        case WM_CANCELMODE:
        case WM_KILLFOCUS:
        case WM_CAPTURECHANGED: {
            HWND cap = GetCapture();
            if (cap && (cap == m_barHitHwnd || cap == m_glassBgHwnd)) {
                ReleaseCapture();
            }
            if (m_isDraggingBarItem) {
                m_isDraggingBarItem = false;
                m_dragItemIdx = -1;
                SaveTaskbarOrder();
                m_barDirty = true;
                if (m_ctx) {
                    m_ctx->RequestFrame();
                }
            } else {
                m_dragItemIdx = -1;
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            // 仅当指针位于媒体胶囊 / Duo / 右侧控制区时滚轮调主音量，避免在应用图标上误触炸音
            if (m_ctx && m_ctx->ConfigMgr().Config().unifiedBarMode) {
                POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                if (m_glassBgHwnd) ScreenToClient(m_glassBgHwnd, &pt);
                const float dipX = static_cast<float>(pt.x) / (m_dpiScale > 0.0f ? m_dpiScale : 1.0f);
                if (dipX >= m_duoPillLocal.left - 8.0f ||
                    (m_mediaPillLocal.right > m_mediaPillLocal.left && dipX >= m_mediaPillLocal.left && dipX <= m_mediaPillLocal.right)) {
                    const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                    const float cur = m_ctx->Audio().Volume();
                    const float step = (delta > 0) ? 0.04f : -0.04f;
                    m_ctx->Audio().SetVolume(std::clamp(cur + step, 0.0f, 1.0f));
                    m_barDirty = true;
                    m_ctx->RequestFrame();
                    return 0;
                }
            }
            break;
        }
        case WM_MBUTTONUP: {
            // 中键点击应用图标：直接新开一个窗口实例（对齐原生 Windows 任务栏高频快捷操作）
            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / (m_dpiScale > 0.0f ? m_dpiScale : 1.0f);
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / (m_dpiScale > 0.0f ? m_dpiScale : 1.0f);
            const int hit = HitTestBarItem(dipX, dipY);
            if (hit > 0 && hit < static_cast<int>(m_barItems.size()) && !m_barItems[hit].fullPath.empty()) {
                std::wstring launchPath = m_barItems[hit].fullPath;
                WorkerPool::Instance().Post([p = std::move(launchPath)]() {
                    ShellExecuteW(nullptr, L"open", p.c_str(), nullptr, nullptr, SW_SHOWDEFAULT);
                });
                return 0;
            }
            break;
        }
        case WM_LBUTTONUP: {
            HWND cap = GetCapture();
            if (cap && (cap == m_barHitHwnd || cap == m_glassBgHwnd)) {
                ReleaseCapture();
            }
            const float dpi = m_dpiScale > 0.0f ? m_dpiScale : 1.0f;
            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / dpi;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / dpi;
            const float upDx = dipX - m_dragDownX;
            const float upDy = dipY - m_dragDownY;
            const bool movedBeyondThreshold = (m_dragItemIdx > 0 && (upDx * upDx + upDy * upDy >= 25.0f));
            // 强状态锁：只要发生过拖拽（m_isDraggingBarItem / m_barDragCommitted / 位移 >= 5 DIP），松手绝不打开应用
            if (m_isDraggingBarItem || m_barDragCommitted || movedBeyondThreshold) {
                const bool needSave = m_isDraggingBarItem;
                m_isDraggingBarItem = false;
                m_barDragCommitted = false;
                m_dragItemIdx = -1;
                if (needSave) {
                    SaveTaskbarOrder();
                }
                m_barDirty = true;
                if (m_ctx) {
                    m_ctx->RequestFrame();
                }
                return 0;
            }
            m_dragItemIdx = -1;
            m_barDragCommitted = false;
            const int hit = HitTestBarItem(dipX, dipY);
            auto ptInR = [](const D2D1_RECT_F& r, float x, float y) {
                return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
            };
            const bool isUnified = m_ctx && m_ctx->ConfigMgr().Config().unifiedBarMode;
            if (hit >= 0) {
                m_pendingFullscreenHide = false;
                ActivateBarItem(hit);
            } else if (isUnified && ptInR(m_searchPillLocal, dipX, dipY)) {
                m_pendingFullscreenHide = false;
                HidePreviewWindow();
                HideDuoQuickPopup();
                m_ctx->ToggleLauncher();
            } else if (isUnified && ptInR(m_mediaPrevLocal, dipX, dipY)) {
                m_ctx->Media().TrySkipPrevious();
            } else if (isUnified && ptInR(m_mediaPlayLocal, dipX, dipY)) {
                m_ctx->Media().TryTogglePlayPause();
            } else if (isUnified && ptInR(m_mediaNextLocal, dipX, dipY)) {
                m_ctx->Media().TrySkipNext();
            } else if (isUnified && ptInR(m_mediaPillLocal, dipX, dipY)) {
                // 点击媒体胶囊封面/歌名区：激活对应音乐播放器窗口
                m_ctx->Media().ActivateCurrentPlayerWindow();
            } else if (dipX >= m_clockPillLocal.left && dipX <= m_clockPillLocal.right &&
                       dipY >= m_clockPillLocal.top && dipY <= m_clockPillLocal.bottom) {
                // 点击右岛时间胶囊：弹出自绘液态玻璃月历浮窗（内含一键打开 Win+N 系统通知中心）
                m_pendingFullscreenHide = false;
                HidePreviewWindow();
                if (m_duoPopupHwnd && m_duoPopupMode == 4) {
                    HideDuoQuickPopup();
                } else {
                    ShowDuoQuickPopup(4);
                }
            } else if (m_pendingFullscreenHide) {
                m_pendingFullscreenHide = false;
                OnFullscreenChanged(true);
            }
            return 0;
        }
        case WM_RBUTTONUP: {
            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
            const int hit = HitTestBarItem(dipX, dipY);
            auto ptInR = [](const D2D1_RECT_F& r, float x, float y) {
                return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
            };
            POINT screenPt{};
            GetCursorPos(&screenPt);
            HWND menuOwner = m_barHitHwnd ? m_barHitHwnd : m_glassBgHwnd;

            // 1. 右键媒体胶囊：切源 / 锁定媒体源 / 重搜歌词
            if (m_ctx && m_ctx->ConfigMgr().Config().unifiedBarMode && ptInR(m_mediaPillLocal, dipX, dipY)) {
                HMENU menu = CreatePopupMenu();
                if (!menu) return 0;
                const std::wstring src = m_ctx->Media().CurrentSourceLabel();
                std::wstring swTxt = L"切换并锁定媒体源" + (src.empty() ? L"" : (L"（当前：" + src + L"）"));
                AppendMenuW(menu, MF_STRING, 2001, swTxt.c_str());
                if (m_ctx->Media().IsSessionPinned()) {
                    AppendMenuW(menu, MF_STRING, 2002, L"解除媒体源锁定（自动跟随前台）");
                }
                AppendMenuW(menu, MF_STRING, 2003, L"激活当前播放器窗口");
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(menu, MF_STRING, 2004, L"重新拉取当前歌曲歌词");
                SetForegroundWindow(menuOwner);
                const UINT cmd = TrackPopupMenuEx(menu, TPM_LEFTALIGN | TPM_BOTTOMALIGN | TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                                  screenPt.x, screenPt.y, menuOwner, nullptr);
                PostMessageW(menuOwner, WM_NULL, 0, 0);
                DestroyMenu(menu);
                if (cmd == 2001) m_ctx->Media().CycleNextSession();
                else if (cmd == 2002) m_ctx->Media().UnlockPinnedSession();
                else if (cmd == 2003) m_ctx->Media().ActivateCurrentPlayerWindow();
                else if (cmd == 2004) m_ctx->Media().ForceRefetchLyrics();
                return 0;
            }

            // 2. 右键开始键：弹出原生风格 Win+X 系统快捷菜单
            if (hit == 0 && !m_barItems.empty() && m_barItems[0].isStart) {
                HidePreviewWindow();
                HMENU menu = CreatePopupMenu();
                if (!menu) return 0;
                AppendMenuW(menu, MF_STRING, 3001, L"Windows 终端 / PowerShell");
                AppendMenuW(menu, MF_STRING, 3002, L"任务管理器");
                AppendMenuW(menu, MF_STRING, 3003, L"文件资源管理器");
                AppendMenuW(menu, MF_STRING, 3004, L"Windows 系统设置");
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(menu, MF_STRING, 3005, L"锁定电脑");
                AppendMenuW(menu, MF_STRING, 3006, L"打开 Vellum 控制中心");
                AppendMenuW(menu, MF_STRING, 3007, L"打开 Vellum 设置中心...");
                SetForegroundWindow(menuOwner);
                const UINT cmd = TrackPopupMenuEx(menu, TPM_LEFTALIGN | TPM_BOTTOMALIGN | TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                                  screenPt.x, screenPt.y, menuOwner, nullptr);
                PostMessageW(menuOwner, WM_NULL, 0, 0);
                DestroyMenu(menu);
                if (cmd == 3001) WorkerPool::Instance().Post([]() { ShellExecuteW(nullptr, L"open", L"wt.exe", nullptr, nullptr, SW_SHOWNORMAL); });
                else if (cmd == 3002) WorkerPool::Instance().Post([]() { ShellExecuteW(nullptr, L"open", L"taskmgr.exe", nullptr, nullptr, SW_SHOWNORMAL); });
                else if (cmd == 3003) WorkerPool::Instance().Post([]() { ShellExecuteW(nullptr, L"open", L"explorer.exe", nullptr, nullptr, SW_SHOWNORMAL); });
                else if (cmd == 3004) WorkerPool::Instance().Post([]() { ShellExecuteW(nullptr, L"open", L"ms-settings:", nullptr, nullptr, SW_SHOWNORMAL); });
                else if (cmd == 3005) LockWorkStation();
                else if (cmd == 3006 && m_ctx) m_ctx->ToggleControlCenter();
                else if (cmd == 3007 && m_ctx) m_ctx->ToggleSettings();
                return 0;
            }

            // 3. 右键底栏空白区域：任务栏快捷菜单
            if (hit < 0 || hit >= static_cast<int>(m_barItems.size()) || m_barItems[hit].onRightSide) {
                if (!m_ctx) return 0;
                HMENU menu = CreatePopupMenu();
                if (!menu) return 0;
                auto& cfg = m_ctx->ConfigMgr().Config();
                AppendMenuW(menu, MF_STRING | (cfg.unifiedBarMode ? MF_CHECKED : MF_UNCHECKED), 4001, L"单条融合胶囊模式");
                AppendMenuW(menu, MF_STRING | (cfg.statusBarShowMetrics ? MF_CHECKED : MF_UNCHECKED), 4002, L"显示 CPU / 内存性能胶囊");
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(menu, MF_STRING, 4003, L"任务管理器");
                AppendMenuW(menu, MF_STRING, 4004, L"Vellum 快捷控制中心");
                AppendMenuW(menu, MF_STRING, 4005, L"Vellum 设置中心...");
                SetForegroundWindow(menuOwner);
                const UINT cmd = TrackPopupMenuEx(menu, TPM_LEFTALIGN | TPM_BOTTOMALIGN | TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                                  screenPt.x, screenPt.y, menuOwner, nullptr);
                PostMessageW(menuOwner, WM_NULL, 0, 0);
                DestroyMenu(menu);
                if (cmd == 4001) m_ctx->SetUnifiedBarMode(!cfg.unifiedBarMode);
                else if (cmd == 4002) {
                    cfg.statusBarShowMetrics = !cfg.statusBarShowMetrics;
                    m_ctx->ConfigMgr().Save();
                    m_barDirty = true;
                    m_ctx->RequestFrame();
                } else if (cmd == 4003) WorkerPool::Instance().Post([]() { ShellExecuteW(nullptr, L"open", L"taskmgr.exe", nullptr, nullptr, SW_SHOWNORMAL); });
                else if (cmd == 4004) m_ctx->ToggleControlCenter();
                else if (cmd == 4005) m_ctx->ToggleSettings();
                return 0;
            }

            // 4. 右键应用图标：完整上下文菜单（激活/新开/管理员运行/固定切换/打开位置/关闭）
            HidePreviewWindow();
            auto itemCopy = m_barItems[hit];
            itemCopy.windows.erase(std::remove_if(itemCopy.windows.begin(), itemCopy.windows.end(), [](HWND h) {
                return !h || !IsWindow(h);
            }), itemCopy.windows.end());

            HMENU menu = CreatePopupMenu();
            if (!menu) return 0;
            constexpr UINT kCmdActivate = 1001;
            constexpr UINT kCmdNewWin = 1002;
            constexpr UINT kCmdRunAdmin = 1005;
            constexpr UINT kCmdTogglePin = 1006;
            constexpr UINT kCmdOpenFolder = 1007;
            constexpr UINT kCmdCloseOne = 1003;
            constexpr UINT kCmdCloseAll = 1004;

            AppendMenuW(menu, MF_STRING, kCmdActivate, itemCopy.windows.empty() ? L"打开应用" : L"切换 / 还原窗口");
            if (!itemCopy.fullPath.empty()) {
                AppendMenuW(menu, MF_STRING, kCmdNewWin, L"新开窗口（中键）");
                AppendMenuW(menu, MF_STRING, kCmdRunAdmin, L"以管理员身份运行");
                AppendMenuW(menu, MF_STRING, kCmdOpenFolder, L"打开文件所在位置");
            }
            if (!itemCopy.normKey.empty()) {
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(menu, MF_STRING, kCmdTogglePin, itemCopy.isPinned ? L"从底栏取消固定" : L"固定到底栏");
            }
            if (!itemCopy.windows.empty()) {
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(menu, MF_STRING, kCmdCloseOne, L"关闭窗口");
                if (itemCopy.windows.size() >= 2) {
                    AppendMenuW(menu, MF_STRING, kCmdCloseAll, L"关闭所有窗口");
                }
            }

            SetForegroundWindow(menuOwner);
            const UINT cmd = TrackPopupMenuEx(
                menu,
                TPM_LEFTALIGN | TPM_BOTTOMALIGN | TPM_RETURNCMD | TPM_RIGHTBUTTON,
                screenPt.x, screenPt.y, menuOwner, nullptr);
            PostMessageW(menuOwner, WM_NULL, 0, 0);
            DestroyMenu(menu);

            if (cmd == kCmdActivate) {
                ActivateBarItem(hit);
            } else if (cmd == kCmdNewWin && !itemCopy.fullPath.empty()) {
                std::wstring launchPath = itemCopy.fullPath;
                WorkerPool::Instance().Post([p = std::move(launchPath)]() {
                    const wchar_t* args = (WindowPreviewPopup::IsNcmCdpSyncEnabled() &&
                        p.find(L"cloudmusic.exe") != std::wstring::npos) ? L"--remote-debugging-port=9222" : nullptr;
                    ShellExecuteW(nullptr, L"open", p.c_str(), args, nullptr, SW_SHOWDEFAULT);
                });
            } else if (cmd == kCmdRunAdmin && !itemCopy.fullPath.empty()) {
                std::wstring launchPath = itemCopy.fullPath;
                WorkerPool::Instance().Post([p = std::move(launchPath)]() {
                    ShellExecuteW(nullptr, L"runas", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                });
            } else if (cmd == kCmdOpenFolder && !itemCopy.fullPath.empty()) {
                std::wstring arg = L"/select,\"" + itemCopy.fullPath + L"\"";
                WorkerPool::Instance().Post([a = std::move(arg)]() {
                    ShellExecuteW(nullptr, L"open", L"explorer.exe", a.c_str(), nullptr, SW_SHOWNORMAL);
                });
            } else if (cmd == kCmdTogglePin && m_ctx && !itemCopy.normKey.empty()) {
                auto& order = m_ctx->ConfigMgr().Config().taskbarOrder;
                const std::string keyUtf8 = ConfigManager::WideToUtf8(itemCopy.normKey);
                auto it = std::find(order.begin(), order.end(), keyUtf8);
                if (itemCopy.isPinned) {
                    if (it != order.end()) order.erase(it);
                    if (hit < static_cast<int>(m_barItems.size())) m_barItems[hit].isPinned = false;
                } else {
                    if (it == order.end()) order.push_back(keyUtf8);
                    if (hit < static_cast<int>(m_barItems.size())) m_barItems[hit].isPinned = true;
                }
                m_ctx->ConfigMgr().Config().winbarPinnedApps = order;
                m_ctx->ConfigMgr().Save();
                TriggerAsyncBarRefresh();
            } else if (cmd == kCmdCloseOne && !itemCopy.windows.empty()) {
                HWND h = itemCopy.windows.front();
                if (m_ctx) m_ctx->Preview().OnTargetWindowMinimizedOrDestroyed(h);
                PostMessageW(h, WM_CLOSE, 0, 0);
            } else if (cmd == kCmdCloseAll) {
                for (HWND h : itemCopy.windows) {
                    if (h && IsWindow(h)) {
                        if (m_ctx) m_ctx->Preview().OnTargetWindowMinimizedOrDestroyed(h);
                        PostMessageW(h, WM_CLOSE, 0, 0);
                    }
                }
            }
            return 0;
        }
        case WM_CONTEXTMENU:
            return 0;
        default:
            break;
        }
    }
    if (msg == WM_APP + 219 && m_enabled && m_barMode) {
        TriggerAsyncBarRefresh();
        return 0;
    }
    if (msg == kMsgBarSnapshotReady && m_enabled && m_barMode) {
        ApplyBarSnapshot(reinterpret_cast<void*>(lParam));
        return 0;
    }
    if (msg == kMsgTrayOverflowReady && m_enabled && m_barMode) {
        if ((!m_trayOverflowScanInFlight || !m_trayOverflowScanInFlight->load(std::memory_order_acquire)) &&
            ((m_duoPopupHwnd && m_duoPopupMode == 3) || m_duoTargetExpanded)) {
            ShowDuoQuickPopup(3);
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerAsyncBarRefresh) {
        KillTimer(m_glassBgHwnd, kTimerAsyncBarRefresh);
        TriggerAsyncBarRefresh();
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerPwaIconRecheck) {
        KillTimer(m_glassBgHwnd, kTimerPwaIconRecheck);
        TriggerAsyncBarRefresh();
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerAutoHidePoll) {
        UpdateAutoHideState();
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerInitSync) {
        KillTimer(m_glassBgHwnd, kTimerInitSync);
        if (m_enabled && !m_fullscreenHidden) {
            TriggerAsyncBarRefresh();
            SyncRealImeState();
            m_deferredHwInitDone = true;
            // 启动 800ms 后后台向全部窗口补发一次 TaskbarCreated 收集存量托盘
            WorkerPool::Instance().Post([]() {
                Sleep(800);
                BroadcastTaskbarCreatedToAllWindows();
            });
            if (m_ctx) {
                m_ctx->LogStartupMilestone("StatusBar_DeferredSyncDone");
            }
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerBarTick && m_barMode && m_ctx) {
        // 同步系统真实输入法（TSF/IMM32 + 键盘布局），彻底杜绝 Shift / Win+Space 切输入法后底栏失步
        const bool prevIme = m_imeChinese;
        SyncRealImeState();
        const bool imeChanged = (prevIme != m_imeChinese);

        // 每 5 秒异步刷新一次运行中应用列表（0ms 主线程阻塞）
        const ULONGLONG now = GetTickCount64();
        if (now - m_barRefreshTick >= 5000) {
            m_barRefreshTick = now;
            TriggerAsyncBarRefresh();
        }
        // 监测托盘图标高频闪烁提醒（微信/QQ 空白帧切换）+ explorer 旁路 HSHELL_FLASH
        if (HANDLE hMap = OpenFileMappingW(FILE_MAP_READ, FALSE, kTraySpyMapName)) {
            if (const auto* mem = static_cast<const TraySpySharedMem*>(
                    MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, sizeof(TraySpySharedMem)))) {
                if (mem->magic == kTraySpyMagic) {
                    if (mem->lastFlashSeq != m_lastTapFlashSeq && mem->lastFlashHwnd != 0 &&
                        mem->lastFlashMs != 0 && (now - mem->lastFlashMs) <= 4000) {
                        m_lastTapFlashSeq = mem->lastFlashSeq;
                        HWND fh = reinterpret_cast<HWND>(static_cast<uintptr_t>(mem->lastFlashHwnd));
                        if (fh && IsWindow(fh)) {
                            m_ctx->MarkHwndFlashing(fh);
                        }
                    }
                    for (uint32_t i = 0; i < kTraySpyMaxItems; ++i) {
                        const auto& rec = mem->items[i];
                        if (rec.active && rec.iconChangeBurst >= 2 && rec.lastIconChangeMs != 0 &&
                            (now - rec.lastIconChangeMs) <= 3000 && rec.pid != 0) {
                            HWND targetHwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(rec.hwnd));
                            if (targetHwnd && IsWindow(targetHwnd)) {
                                m_ctx->MarkHwndFlashing(targetHwnd);
                            }
                        }
                    }
                }
                UnmapViewOfFile(mem);
            }
            CloseHandle(hMap);
        }
        // 有新消息呼吸动画或跨分钟时触发重绘；空闲无闪烁时 0.0% CPU
        SYSTEMTIME lt{};
        GetLocalTime(&lt);
        if ((imeChanged || m_ctx->HasAnyFlashingApp() || static_cast<int>(lt.wMinute) != m_lastClockMinute ||
             m_ctx->ConfigMgr().Config().statusBarShowMetrics) && !m_duoAnimating) {
            m_lastClockMinute = static_cast<int>(lt.wMinute);
            RenderBarFrame();
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerTrayOverflowCleanup) {
        KillTimer(m_glassBgHwnd, kTimerTrayOverflowCleanup);
        DesktopHelper::EndTempTrayAccess();
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerPreviewGuard) {
        if (!m_previewHwnd || !IsWindowVisible(m_previewHwnd)) {
            KillTimer(m_glassBgHwnd, kTimerPreviewGuard);
            m_previewLeaveAt = 0;
            return 0;
        }
        // 前台窗口切换时立刻关闭预览浮窗
        HWND curFg = GetForegroundWindow();
        if (m_previewOpenedFgHwnd && curFg != m_previewOpenedFgHwnd && curFg != m_previewHwnd) {
            HidePreviewWindow();
            return 0;
        }
        POINT pt{};
        GetCursorPos(&pt);
        RECT popRc{};
        GetWindowRect(m_previewHwnd, &popRc);

        bool inSafeZone = PtInRect(&popRc, pt) != FALSE;
        if (!inSafeZone && m_previewAppIdx > 0 && m_previewAppIdx < static_cast<int>(m_barItems.size())) {
            const D2D1_RECT_F& ir = m_barItems[m_previewAppIdx].rect;
            RECT trigRc{
                m_bgWinX + static_cast<LONG>(std::lround(ir.left * m_dpiScale)),
                m_bgWinY + static_cast<LONG>(std::lround(ir.top * m_dpiScale)),
                m_bgWinX + static_cast<LONG>(std::lround(ir.right * m_dpiScale)),
                m_bgWinY + static_cast<LONG>(std::lround(ir.bottom * m_dpiScale))
            };
            // 透明桥接区：连接触发图标上沿与浮窗下沿，避免鼠标跨缝时提前消失
            RECT bridgeRc{
                std::min(trigRc.left, popRc.left),
                std::min(popRc.bottom, trigRc.top),
                std::max(trigRc.right, popRc.right),
                std::max(popRc.bottom, trigRc.top)
            };
            if (PtInRect(&trigRc, pt) || PtInRect(&bridgeRc, pt)) {
                inSafeZone = true;
            }
        }

        // 在安全区外发生鼠标点击 → 立刻关闭预览与全屏 Peek
        if (!inSafeZone &&
            (((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
             ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0))) {
            HidePreviewWindow();
            return 0;
        }
        if (inSafeZone) {
            m_previewLeaveAt = 0;
            return 0;
        }
        const ULONGLONG nowTick = GetTickCount64();
        if (m_previewLeaveAt == 0) {
            m_previewLeaveAt = nowTick;
        } else if (nowTick - m_previewLeaveAt >= 200) {
            HidePreviewWindow();
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerDuoHoverGuard) {
        if (!m_duoTargetExpanded) {
            KillTimer(m_glassBgHwnd, kTimerDuoHoverGuard);
            m_duoLeaveAt = 0;
            return 0;
        }
        // 正在拖拽亮度/音量滑块或原生溢出托盘打开期间，绝对不自动收起
        if (m_duoPopupDragSlider != 0) {
            m_duoLeaveAt = 0;
            return 0;
        }
        HWND ov1 = FindWindowW(L"NotifyIconOverflowWindow", nullptr);
        HWND ov2 = FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr);
        if ((ov1 && IsWindowVisible(ov1)) || (ov2 && IsWindowVisible(ov2))) {
            m_duoLeaveAt = 0;
            return 0;
        }
        POINT pt{};
        GetCursorPos(&pt);
        const bool inside = IsPointInDuoUnionRect(pt);
        if (inside) {
            m_duoLeaveAt = 0;
            return 0;
        }
        // 在联合热区外点击鼠标左/右键 → 关闭浮窗并解锁中岛
        if (!m_duoAnimating &&
            (((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
             ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0))) {
            m_duoLeaveAt = 0;
            if (m_duoPopupHwnd != nullptr) {
                HideDuoQuickPopup();
                return 0;
            }
            KillTimer(m_glassBgHwnd, kTimerDuoHoverGuard);
            StartDuoAnimation(false);
            return 0;
        }
        // 只要托盘或快捷浮窗处于打开状态，完全挂起 hover-out 收起，锁定中岛展开态
        if (m_duoPopupHwnd != nullptr) {
            m_duoLeaveAt = 0;
            return 0;
        }
        if (m_duoAnimating) {
            return 0;
        }
        const ULONGLONG nowTick = GetTickCount64();
        if (m_duoLeaveAt == 0) {
            m_duoLeaveAt = nowTick;
            return 0;
        }
        if (nowTick - m_duoLeaveAt >= 280) {
            m_duoLeaveAt = 0;
            KillTimer(m_glassBgHwnd, kTimerDuoHoverGuard);
            StartDuoAnimation(false);
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerPeekShow) {
        KillTimer(m_glassBgHwnd, kTimerPeekShow);
        if (m_pendingPeekTargetHwnd && m_previewHwnd && IsWindowVisible(m_previewHwnd) && m_previewHoverCard >= 0) {
            ShowAeroPeek(m_pendingPeekTargetHwnd);
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerPreviewShow) {
        KillTimer(m_glassBgHwnd, kTimerPreviewShow);
        if (!m_isDraggingBarItem && m_pendingPreviewIdx > 0 && m_pendingPreviewIdx == m_hoverItem) {
            ShowPreviewForItem(m_pendingPreviewIdx);
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerPreviewHide) {
        KillTimer(m_glassBgHwnd, kTimerPreviewHide);
        POINT pt{};
        GetCursorPos(&pt);
        RECT pr{};
        bool inPreview = m_previewHwnd && IsWindowVisible(m_previewHwnd) &&
                         GetWindowRect(m_previewHwnd, &pr) && PtInRect(&pr, pt);
        bool inBarIcon = false;
        if (!inPreview && m_glassBgHwnd && m_hoverItem > 0) {
            POINT c = pt;
            ScreenToClient(m_glassBgHwnd, &c);
            const float dx = static_cast<float>(c.x) / m_dpiScale;
            const float dy = static_cast<float>(c.y) / m_dpiScale;
            inBarIcon = (HitTestBarItem(dx, dy) == m_previewAppIdx);
        }
        if (!inPreview && !inBarIcon) {
            HidePreviewWindow();
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerDuoAnim) {
        StepDuoAnimation();
        RenderBarFrame();
        return 0;
    }
    // 右岛伸缩动画：只在需要动的时候以 16ms 跑，静止时不占 CPU
    if (msg == WM_TIMER && wParam == kTimerIslandAnim) {
        const bool settled = std::abs(m_rightExpandT - (m_rightExpanded ? 1.0f : 0.0f)) < 0.002f;
        bool anyHoverAnim = false;
        for (float v : m_itemHoverT) {
            if (v > 0.001f && v < 0.999f) {
                anyHoverAnim = true;
                break;
            }
        }
        if (settled && !anyHoverAnim && !m_rightHovered) {
            KillTimer(m_glassBgHwnd, kTimerIslandAnim);
        }
        return 0;
    }
    return DefWindowProcW(m_glassBgHwnd, msg, wParam, lParam);
}


void StatusBarModule::OnFullscreenChanged(bool isFullscreen) {
    if (!m_enabled) {
        m_fullscreenHidden = isFullscreen;
        UpdateFullscreenHooks();
        return;
    }
    if (isFullscreen) {
        // 全屏按 Win 键呼出后进入固定态：在用户再次点击全屏屏幕之前绝不自动隐藏状态栏
        if (m_fullscreenWinPinned) {
            return;
        }
        // 关键：全屏游戏里按 Win 呼出开始菜单后，点击状态栏图标的 WM_LBUTTONDOWN 会先关闭开始菜单、
        // 让全屏游戏瞬间重获焦点并触发 OnFullscreenChanged(true)。若此时立刻 SW_HIDE 状态栏，
        // 会吃掉紧随其后的 WM_LBUTTONUP 导致点击应用完全无响应！此处检测到正在按键或预览选窗则延迟隐藏。
        if (m_dragItemIdx >= 0 || (m_ctx && m_ctx->Preview().IsVisible() && m_ctx->Preview().CurrentOwner() == this)) {
            m_pendingFullscreenHide = true;
            return;
        }
        m_pendingFullscreenHide = false;
        m_fullscreenHidden = true;
        HideDuoQuickPopup();
        HideAeroPeek();
        HidePreviewWindow();
        if (m_glassBgHwnd) {
            ShowWindow(m_glassBgHwnd, SW_HIDE);
        }
        if (m_barHitHwnd) {
            ShowWindow(m_barHitHwnd, SW_HIDE);
        }
        if (m_duoHitHwnd) {
            ShowWindow(m_duoHitHwnd, SW_HIDE);
        }
        UpdateFullscreenHooks();
    } else {
        m_pendingFullscreenHide = false;
        m_fullscreenHidden = false;
        m_fullscreenWinPinned = false;
        if (m_glassBgHwnd) {
            ShowWindow(m_glassBgHwnd, SW_SHOWNOACTIVATE);
            SetWindowPos(m_glassBgHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
        if (m_barHitHwnd && m_barMode) {
            SyncBarHitWindow(true);
            ShowWindow(m_barHitHwnd, SW_SHOWNOACTIVATE);
        }
        if (m_duoHitHwnd) {
            ShowWindow(m_duoHitHwnd, SW_SHOWNOACTIVATE);
            SetWindowPos(m_duoHitHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
        UpdateFullscreenHooks();
        ApplyToSystemTaskbars();
        RenderBarFrame();
    }
}

void StatusBarModule::OnDesktopShown() {
    if (m_enabled && !m_fullscreenHidden) {
        ApplyToSystemTaskbars();
    }
}

void StatusBarModule::OnThemeChanged(bool isLightTheme) {
    m_isLightTheme = isLightTheme;
    m_barDirty = true;
    if (m_enabled) {
        if (m_duoPopupHwnd) {
            RenderDuoQuickPopup();
        }
        ApplyToSystemTaskbars();
        if (m_ctx) m_ctx->RequestFrame();
    }
}

void StatusBarModule::OnThemePresetChanged(const std::string&) {
    if (!m_ctx) return;
    m_isLightTheme = m_ctx->CurrentThemePalette().isLight;
    m_barDirty = true;
    if (m_enabled) {
        if (m_duoPopupHwnd) RenderDuoQuickPopup();
        m_ctx->RequestFrame();
    }
}

void StatusBarModule::OnExplorerRestarted() {
    if (!m_enabled) return;
    m_tapAttached = false;
    m_tapExplorerPid = 0;
    ApplyToSystemTaskbars();
    TriggerAsyncBarRefresh();
}

void StatusBarModule::OnDisplayChanged() {
    if (m_enabled) {
        RefreshDpiScale();
        if (m_barMode) {
            RegisterAppBar();
        }
        if (m_ctx && m_glassBgHwnd) {
            m_ctx->ApplyCaptureAffinity(m_glassBgHwnd);
        }
        m_hitRgnPendingSync = true;
        m_barDirty = true;
        ApplyToSystemTaskbars();
        if (m_ctx) m_ctx->RequestFrame();
    }
}

void StatusBarModule::OnDeviceLost() {
    HideDuoQuickPopup();
    HideAeroPeek();
    HidePreviewWindow();
    ReleaseRenderResources();
}

void StatusBarModule::OnDeviceRestored() {
    if (m_enabled && m_glassBgHwnd) {
        if (HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
            SyncAndRenderGlass(mainTray);
        }
        TriggerAsyncBarRefresh();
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

} // namespace lg
