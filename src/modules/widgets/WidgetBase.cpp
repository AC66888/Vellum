#include "modules/widgets/WidgetBase.h"
#include "core/AppContext.h"
#include "core/GlassBackdrop.h"

#include <dwmapi.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>

namespace lg {

namespace {
constexpr wchar_t kWidgetOverlayClass[] = L"LiquidGlassWidgetOverlay";
constexpr wchar_t kWidgetBackdropClass[] = L"LiquidGlassWidgetBackdrop";
constexpr UINT kMenuIdLockPos = 42001;
constexpr UINT kMenuIdHideWidget = 42002;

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
} // namespace

WidgetBase::WidgetBase(float widthDip, float heightDip, float cornerRadiusDip)
    : m_widthDip(widthDip)
    , m_heightDip(heightDip)
    , m_cornerRadiusDip(cornerRadiusDip) {}

WidgetBase::~WidgetBase() {
    Destroy();
}

bool WidgetBase::Create(AppContext& ctx, const WidgetConfig& cfg, POINT defaultPosPx, HostCallbacks callbacks) {
    m_ctx = &ctx;
    m_callbacks = std::move(callbacks);
    m_locked = cfg.locked;
    m_isLightTheme = ctx.IsLightTheme();

    HINSTANCE hInst = ctx.Instance();

    WNDCLASSEXW wcOverlay{};
    wcOverlay.cbSize = sizeof(wcOverlay);
    wcOverlay.lpfnWndProc = &WidgetBase::OverlayWndProc;
    wcOverlay.hInstance = hInst;
    wcOverlay.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wcOverlay.lpszClassName = kWidgetOverlayClass;
    RegisterClassExW(&wcOverlay);

    WNDCLASSEXW wcBackdrop{};
    wcBackdrop.cbSize = sizeof(wcBackdrop);
    wcBackdrop.lpfnWndProc = &WidgetBase::BackdropWndProc;
    wcBackdrop.hInstance = hInst;
    wcBackdrop.lpszClassName = kWidgetBackdropClass;
    RegisterClassExW(&wcBackdrop);

    // 单层 DirectComposition 渲染窗（零 GDI Acrylic 背板，彻底消除 Win11 直角灰块/黑白块）
    m_overlayHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kWidgetOverlayClass,
        L"LiquidGlassWidget",
        WS_POPUP,
        0, 0, 100, 100,
        nullptr,
        nullptr,
        hInst,
        this);
    if (!m_overlayHwnd) {
        Destroy();
        return false;
    }

    m_dpiScale = static_cast<float>(GetDpiForWindow(m_overlayHwnd)) / 96.0f;
    m_widthPx = std::max(static_cast<int>(std::lround(m_widthDip * m_dpiScale)), 1);
    m_heightPx = std::max(static_cast<int>(std::lround(m_heightDip * m_dpiScale)), 1);

    if (cfg.x >= 0 && cfg.y >= 0) {
        m_posX = cfg.x;
        m_posY = cfg.y;
    } else {
        m_posX = defaultPosPx.x;
        m_posY = defaultPosPx.y;
    }

    // 确保位置落在当前桌面工作区内
    HMONITOR hMon = MonitorFromPoint(POINT{ m_posX, m_posY }, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hMon, &mi)) {
        m_posX = std::clamp(m_posX, static_cast<int>(mi.rcWork.left), static_cast<int>(mi.rcWork.right - m_widthPx));
        m_posY = std::clamp(m_posY, static_cast<int>(mi.rcWork.top), static_cast<int>(mi.rcWork.bottom - m_heightPx));
    }

    SyncBounds(false);

    if (!CreateRenderResources()) {
        Destroy();
        return false;
    }

    if (!OnCreateContent()) {
        Destroy();
        return false;
    }

    if (!m_ctx->IsFullscreen()) {
        ShowWindow(m_overlayHwnd, SW_SHOWNOACTIVATE);
        SyncBounds(false);
        RenderNow();
    } else {
        m_fullscreenHidden = true;
    }

    return true;
}

void WidgetBase::Destroy() {
    OnDestroyContent();
    ReleaseRenderResources();

    if (m_overlayHwnd) {
        DestroyWindow(m_overlayHwnd);
        m_overlayHwnd = nullptr;
    }
    if (m_backdropHwnd) {
        DestroyWindow(m_backdropHwnd);
        m_backdropHwnd = nullptr;
    }
    m_lastRegionW = 0;
    m_lastRegionH = 0;
    m_ctx = nullptr;
}

bool WidgetBase::CreateRenderResources() {
    ReleaseRenderResources();
    if (!m_ctx || !m_overlayHwnd) {
        return false;
    }

    auto& graphics = m_ctx->Graphics();
    if (!graphics.CreateD2DDeviceContext(m_d2dContext)) {
        return false;
    }
    if (!graphics.CreateSwapChainForComposition(
            static_cast<UINT>(m_widthPx),
            static_cast<UINT>(m_heightPx),
            m_swapChain)) {
        return false;
    }
    if (!BindBackBuffer()) {
        return false;
    }

    IDCompositionDesktopDevice* dcomp = graphics.DCompDevice();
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

void WidgetBase::ReleaseRenderResources() {
    if (m_d2dContext) {
        m_d2dContext->SetTarget(nullptr);
    }
    m_targetBitmap.Reset();
    m_dcompVisual.Reset();
    m_dcompTarget.Reset();
    m_swapChain.Reset();
    m_d2dContext.Reset();
}

bool WidgetBase::BindBackBuffer() {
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

void WidgetBase::ApplyBackdropAcrylic(bool /*isLightTheme*/) {
    GlassBackdrop::ApplyAcrylic(m_backdropHwnd, 0x06000000u);
}

void WidgetBase::UpdateBackdropRoundRegion() {
    if (!m_backdropHwnd || m_widthPx <= 0 || m_heightPx <= 0) {
        return;
    }
    if (m_widthPx == m_lastRegionW && m_heightPx == m_lastRegionH) {
        return;
    }
    m_lastRegionW = m_widthPx;
    m_lastRegionH = m_heightPx;

    GlassBackdrop::ApplyRoundedClip(m_backdropHwnd, m_widthPx, m_heightPx, m_cornerRadiusDip, m_dpiScale);
}

void WidgetBase::SyncBounds(bool elevateAboveDesktop) {
    if (!m_overlayHwnd) {
        return;
    }
    m_allowElevate = true;
    SetWindowPos(
        m_overlayHwnd,
        elevateAboveDesktop ? HWND_TOP : HWND_BOTTOM,
        m_posX,
        m_posY,
        m_widthPx,
        m_heightPx,
        SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    m_allowElevate = false;
}

void WidgetBase::DrawGlassCapsule(ID2D1DeviceContext* dc) {
    if (!m_ctx) {
        return;
    }
    const D2D1_RECT_F rect = D2D1::RectF(0.0f, 0.0f, m_widthDip, m_heightDip);
    GlassBackdrop::DrawLiquidGlassSurface(
        dc,
        m_ctx->Graphics().D2DFactory(),
        m_ctx->Graphics().BlurredWallpaper(),
        m_ctx->Graphics().WallpaperMonitorRect(),
        rect,
        m_cornerRadiusDip,
        static_cast<float>(m_posX),
        static_cast<float>(m_posY),
        m_dpiScale,
        1.0f,
        m_isLightTheme,
        false);
}

void WidgetBase::RenderNow() {
    if (!m_d2dContext || !m_swapChain || !m_ctx || m_fullscreenHidden) {
        return;
    }

    m_d2dContext->BeginDraw();
    m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
    m_d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    DrawGlassCapsule(m_d2dContext.Get());
    OnDrawContent(m_d2dContext.Get(), m_widthDip, m_heightDip, m_isLightTheme);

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

void WidgetBase::SetFullscreenHidden(bool hidden) {
    m_fullscreenHidden = hidden;
    OnFullscreenStateChanged(hidden);
    if (!m_overlayHwnd) {
        return;
    }
    if (hidden) {
        ShowWindow(m_overlayHwnd, SW_HIDE);
    } else {
        ShowWindow(m_overlayHwnd, SW_SHOWNOACTIVATE);
        SyncBounds(false);
        RenderNow();
    }
}

void WidgetBase::OnDesktopShown() {
    if (!m_fullscreenHidden && m_overlayHwnd) {
        SyncBounds(true);
    }
}

void WidgetBase::RefreshTheme(bool isLightTheme) {
    m_isLightTheme = isLightTheme;
    ApplyBackdropAcrylic(m_isLightTheme);
    RenderNow();
}

void WidgetBase::RefreshDisplayGeometry() {
    if (!m_overlayHwnd) {
        return;
    }
    m_dpiScale = static_cast<float>(GetDpiForWindow(m_overlayHwnd)) / 96.0f;
    m_widthPx = std::max(static_cast<int>(std::lround(m_widthDip * m_dpiScale)), 1);
    m_heightPx = std::max(static_cast<int>(std::lround(m_heightDip * m_dpiScale)), 1);
    m_lastRegionW = 0;
    m_lastRegionH = 0;

    if (m_swapChain && m_d2dContext) {
        m_d2dContext->SetTarget(nullptr);
        m_targetBitmap.Reset();
        m_swapChain->ResizeBuffers(2, static_cast<UINT>(m_widthPx), static_cast<UINT>(m_heightPx), DXGI_FORMAT_B8G8R8A8_UNORM, 0);
        BindBackBuffer();
    }
    SyncBounds(false);
    RenderNow();
}

void WidgetBase::OnDeviceLost() {
    OnDestroyContent();
    ReleaseRenderResources();
}

void WidgetBase::OnDeviceRestored() {
    if (CreateRenderResources()) {
        OnCreateContent();
        RenderNow();
    }
}

POINT WidgetBase::ApplyMagneticSnap(int rawX, int rawY) const {
    HMONITOR hMon = MonitorFromPoint(POINT{ rawX + m_widthPx / 2, rawY + m_heightPx / 2 }, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hMon, &mi)) {
        return POINT{ rawX, rawY };
    }

    const int margin = static_cast<int>(std::lround(16.0f * m_dpiScale));
    const int snap = static_cast<int>(std::lround(18.0f * m_dpiScale));

    int x = std::clamp(rawX, static_cast<int>(mi.rcWork.left), static_cast<int>(mi.rcWork.right - m_widthPx));
    int y = std::clamp(rawY, static_cast<int>(mi.rcWork.top), static_cast<int>(mi.rcWork.bottom - m_heightPx));

    const int leftEdge = static_cast<int>(mi.rcWork.left) + margin;
    const int rightEdge = static_cast<int>(mi.rcWork.right) - m_widthPx - margin;
    const int topEdge = static_cast<int>(mi.rcWork.top) + margin;
    const int bottomEdge = static_cast<int>(mi.rcWork.bottom) - m_heightPx - margin;

    if (std::abs(x - leftEdge) <= snap) {
        x = leftEdge;
    } else if (std::abs(x - rightEdge) <= snap) {
        x = rightEdge;
    }

    if (std::abs(y - topEdge) <= snap) {
        y = topEdge;
    } else if (std::abs(y - bottomEdge) <= snap) {
        y = bottomEdge;
    }

    return POINT{ x, y };
}

void WidgetBase::ShowContextMenu(POINT screenPt) {
    HMENU hMenu = CreatePopupMenu();
    if (!hMenu) {
        return;
    }

    AppendMenuW(hMenu, MF_STRING | (m_locked ? MF_CHECKED : MF_UNCHECKED), kMenuIdLockPos, L"锁定位置");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, kMenuIdHideWidget, L"隐藏该组件");

    SetForegroundWindow(m_overlayHwnd);
    UINT cmd = TrackPopupMenuEx(
        hMenu,
        TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
        screenPt.x,
        screenPt.y,
        m_overlayHwnd,
        nullptr);
    PostMessageW(m_overlayHwnd, WM_NULL, 0, 0);
    DestroyMenu(hMenu);

    if (cmd == kMenuIdLockPos) {
        m_locked = !m_locked;
        if (m_callbacks.onLockedChanged) {
            m_callbacks.onLockedChanged(m_locked);
        }
    } else if (cmd == kMenuIdHideWidget) {
        if (m_callbacks.onRequestHide) {
            // 回调中将销毁本对象，调用后立即返回不再访问成员
            auto cb = m_callbacks.onRequestHide;
            cb();
        }
    }
}

LRESULT CALLBACK WidgetBase::BackdropWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    return GlassBackdrop::HandleBackdropMessage(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK WidgetBase::OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    WidgetBase* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<WidgetBase*>(cs->lpCreateParams);
        if (self) {
            self->m_overlayHwnd = hwnd;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<WidgetBase*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self) {
        return self->HandleOverlayMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT WidgetBase::HandleOverlayMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    LRESULT customResult = 0;
    if (OnCustomMessage(msg, wParam, lParam, customResult)) {
        return customResult;
    }

    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_WINDOWPOSCHANGING: {
        auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
        if (wp && !m_allowElevate) {
            // 禁止 Overlay 自行改变 Z 序（避免落到 Backdrop 后方导致闪烁或升到其他软件之上）
            wp->flags |= SWP_NOZORDER;
        }
        return 0;
    }

    case WM_LBUTTONDOWN: {
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        if (OnPointerDown(dipX, dipY)) {
            return 0;
        }
        if (!m_locked) {
            POINT screenPt{};
            GetCursorPos(&screenPt);
            m_dragging = true;
            m_dragOffset.x = screenPt.x - m_posX;
            m_dragOffset.y = screenPt.y - m_posY;
            SetCapture(m_overlayHwnd);
        }
        return 0;
    }

    case WM_MOUSEMOVE: {
        if (m_dragging) {
            POINT screenPt{};
            GetCursorPos(&screenPt);
            POINT snapped = ApplyMagneticSnap(screenPt.x - m_dragOffset.x, screenPt.y - m_dragOffset.y);
            if (snapped.x != m_posX || snapped.y != m_posY) {
                m_posX = snapped.x;
                m_posY = snapped.y;
                SyncBounds(false);
                RenderNow();
            }
            return 0;
        }

        if (!m_trackingMouse) {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = m_overlayHwnd;
            TrackMouseEvent(&tme);
            m_trackingMouse = true;
        }
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        OnPointerMove(dipX, dipY);
        return 0;
    }

    case WM_MOUSELEAVE:
        m_trackingMouse = false;
        OnPointerLeave();
        return 0;

    case WM_LBUTTONUP: {
        if (m_dragging) {
            m_dragging = false;
            ReleaseCapture();
            if (m_callbacks.onPositionChanged) {
                m_callbacks.onPositionChanged(m_posX, m_posY);
            }
            return 0;
        }
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        OnPointerUp(dipX, dipY);
        return 0;
    }

    case WM_RBUTTONUP: {
        POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ClientToScreen(m_overlayHwnd, &pt);
        ShowContextMenu(pt);
        return 0;
    }

    case WM_TIMER:
        OnWidgetTimer(wParam);
        return 0;

    case WM_DPICHANGED: {
        RefreshDisplayGeometry();
        return 0;
    }

    default:
        return DefWindowProcW(m_overlayHwnd, msg, wParam, lParam);
    }
}

} // namespace lg
