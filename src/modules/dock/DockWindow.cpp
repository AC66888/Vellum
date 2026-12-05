#include "modules/dock/DockWindow.h"
#include "core/AppContext.h"
#include "core/GlassBackdrop.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>

namespace lg {

namespace {
constexpr wchar_t kOverlayClassName[] = L"LiquidGlassDockOverlay";
constexpr wchar_t kBackdropClassName[] = L"LiquidGlassDockBackdrop";
constexpr UINT kMenuIdLaunchNew = 41001;
constexpr UINT kMenuIdUnpin = 41002;
constexpr UINT kMenuIdPinToDock = 41003;
constexpr UINT kMenuIdOpenRecycle = 41004;
constexpr UINT kMenuIdEmptyRecycle = 41005;
constexpr UINT kMenuIdRestoreBuiltins = 41006;
constexpr UINT kMenuIdAddApp = 41007;
constexpr UINT kMenuIdAddFolder = 41008;
constexpr UINT kMenuIdMoveLeft = 41009;
constexpr UINT kMenuIdMoveRight = 41010;
} // namespace

DockWindow::~DockWindow() {
    Destroy();
}

bool DockWindow::Create(AppContext& ctx, Callbacks callbacks) {
    m_ctx = &ctx;
    m_callbacks = std::move(callbacks);
    m_isLightTheme = ctx.IsLightTheme();
    m_baseIconSize = std::clamp(ctx.ConfigMgr().Config().iconSize, 32.0f, 72.0f);
    m_maxScale = std::clamp(ctx.ConfigMgr().Config().maxScale, 1.15f, 1.8f);
    m_capsuleRadius = std::clamp(ctx.ConfigMgr().Config().dockCornerRadius, 8.0f, 28.0f);
    m_userOpacity = std::clamp(ctx.ConfigMgr().Config().dockOpacity, 0.35f, 1.0f);

    HINSTANCE hInst = ctx.Instance();

    WNDCLASSEXW wcOverlay{};
    wcOverlay.cbSize = sizeof(wcOverlay);
    wcOverlay.lpfnWndProc = &DockWindow::OverlayWndProc;
    wcOverlay.hInstance = hInst;
    wcOverlay.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wcOverlay.lpszClassName = kOverlayClassName;
    RegisterClassExW(&wcOverlay);

    WNDCLASSEXW wcBackdrop{};
    wcBackdrop.cbSize = sizeof(wcBackdrop);
    wcBackdrop.lpfnWndProc = &DockWindow::BackdropWndProc;
    wcBackdrop.hInstance = hInst;
    wcBackdrop.lpszClassName = kBackdropClassName;
    RegisterClassExW(&wcBackdrop);

    // 获取主显示器 DPI、工作区与物理屏幕范围
    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);
    m_workArea = mi.rcWork;
    m_monitorArea = mi.rcMonitor;

    // 独立单层 DirectComposition 前景渲染窗（彻底移除 Win11 易发黑白块的 GDI Acrylic 背板窗）
    m_overlayHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kOverlayClassName,
        L"LiquidGlassDock",
        WS_POPUP,
        0, 0, 200, 100,
        nullptr,
        nullptr,
        hInst,
        this);
    if (!m_overlayHwnd) {
        Destroy();
        return false;
    }

    UINT dpi = GetDpiForWindow(m_overlayHwnd);
    m_dpiScale = static_cast<float>(dpi) / 96.0f;

    // 启用文件/文件夹拖放（显式放行 UIPI 拖放消息，确保不同权限下拖拽均生效）
    DragAcceptFiles(m_overlayHwnd, TRUE);
    ChangeWindowMessageFilterEx(m_overlayHwnd, WM_DROPFILES, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(m_overlayHwnd, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(m_overlayHwnd, 0x0049 /*WM_COPYGLOBALDATA*/, MSGFLT_ALLOW, nullptr);

    UpdateLayoutMetrics(true);
    SyncWindowBounds();

    if (!m_renderer.Initialize(
            ctx.Graphics(),
            m_overlayHwnd,
            static_cast<UINT>(std::max(m_overlayW, 1)),
            static_cast<UINT>(std::max(m_overlayH, 1)),
            m_dpiScale)) {
        Destroy();
        return false;
    }

    ShowWindow(m_overlayHwnd, SW_SHOWNOACTIVATE);
    m_isVisible = true;
    m_opacity.Snap(1.0f);

    return true;
}

void DockWindow::Destroy() {
    m_renderer.Shutdown();
    if (m_overlayHwnd) {
        DestroyWindow(m_overlayHwnd);
        m_overlayHwnd = nullptr;
    }
    if (m_backdropHwnd) {
        DestroyWindow(m_backdropHwnd);
        m_backdropHwnd = nullptr;
    }
    m_items.clear();
    m_separatorXs.clear();
}

void DockWindow::ApplyBackdropAcrylic(bool /*isLightTheme*/) {
    GlassBackdrop::ApplyAcrylic(m_backdropHwnd, 0x06000000u);
}

void DockWindow::UpdateBackdropRoundRegion(int widthPx, int heightPx, int /*radiusPx*/) {
    if (!m_backdropHwnd || widthPx <= 0 || heightPx <= 0) {
        return;
    }
    if (widthPx == m_lastBackdropW && heightPx == m_lastBackdropH) {
        return;
    }
    m_lastBackdropW = widthPx;
    m_lastBackdropH = heightPx;

    GlassBackdrop::ApplyRoundedClip(m_backdropHwnd, widthPx, heightPx, m_capsuleRadius, m_dpiScale);
}

void DockWindow::SetItems(std::vector<DockIconViewModel> items) {
    // 继承已有图标的弹簧缩放与点击弹跳状态，避免刷新运行态时图标闪烁跳变
    const auto oldItems = std::move(m_items);
    m_items = std::move(items);
    for (auto& nw : m_items) {
        for (const auto& old : oldItems) {
            if (old.kind == nw.kind && old.builtin == nw.builtin && old.targetPath == nw.targetPath) {
                nw.scale = old.scale;
                nw.liftY = old.liftY;
                nw.clickBounce = old.clickBounce;
                break;
            }
        }
    }
    if (m_hoveredIndex >= static_cast<int>(m_items.size())) {
        m_hoveredIndex = -1;
        m_tooltipAlpha.target = 0.0f;
    }
    UpdateLayoutMetrics(oldItems.empty());
    SyncWindowBounds();
    m_dirty = true;
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

void DockWindow::UpdateLayoutMetrics(bool snapGeometry) {
    const size_t count = m_items.size();
    float contentWidth = 0.0f;
    size_t sepCount = 0;

    if (count == 0) {
        contentWidth = m_baseIconSize * 2.0f;
    } else {
        for (size_t i = 0; i < count; ++i) {
            if (i > 0) {
                if (m_items[i].section != m_items[i - 1].section) {
                    contentWidth += m_separatorGap;
                    ++sepCount;
                } else {
                    contentWidth += m_iconSpacing;
                }
            }
            contentWidth += m_baseIconSize * m_items[i].scale.value;
        }
    }

    float targetCapsuleW = contentWidth + m_capsulePadX * 2.0f;
    if (snapGeometry) {
        m_capsuleWidth.Snap(targetCapsuleW);
    } else {
        m_capsuleWidth.target = targetCapsuleW;
    }

    const float capsuleH = m_baseIconSize + m_capsulePadY * 2.0f;
    const float maxPossibleContentW = (count == 0)
        ? (m_baseIconSize * 2.0f)
        : (static_cast<float>(count) * m_baseIconSize * m_maxScale +
           static_cast<float>(count > sepCount + 1 ? count - 1 - sepCount : 0) * m_iconSpacing +
           static_cast<float>(sepCount) * m_separatorGap);
    const float maxOverlayW = std::max(m_capsuleWidth.value, maxPossibleContentW + m_capsulePadX * 2.0f) + m_sideHeadroom * 2.0f;
    const float overlayH = capsuleH + m_topHeadroom + m_bottomHeadroom;

    const bool taskbarHidden = m_ctx && m_ctx->ConfigMgr().Config().hideSystemTaskbar;
    const RECT& anchorRect = taskbarHidden ? m_monitorArea : m_workArea;
    const int anchorW = anchorRect.right - anchorRect.left;
    const int bottomMarginPx = static_cast<int>(std::lround(
        static_cast<float>(m_ctx ? m_ctx->ConfigMgr().Config().bottomMargin : 12) * m_dpiScale));

    const float capsuleW = m_capsuleWidth.value;
    m_backdropW = static_cast<int>(std::lround(capsuleW * m_dpiScale));
    m_backdropH = static_cast<int>(std::lround(capsuleH * m_dpiScale));
    m_backdropX = anchorRect.left + (anchorW - m_backdropW) / 2;
    m_backdropY = anchorRect.bottom - bottomMarginPx - m_backdropH;

    m_overlayW = static_cast<int>(std::ceil(maxOverlayW * m_dpiScale));
    m_overlayH = static_cast<int>(std::ceil(overlayH * m_dpiScale));
    m_overlayX = anchorRect.left + (anchorW - m_overlayW) / 2;
    m_overlayY = m_backdropY - static_cast<int>(std::lround(m_topHeadroom * m_dpiScale));

    // 计算每个图标与垂直分隔线在 Overlay 坐标系（DIP）中的精确位置
    const float overlayDipW = static_cast<float>(m_overlayW) / m_dpiScale;
    const float capsuleLeft = (overlayDipW - capsuleW) * 0.5f;
    const float capsuleTop = m_topHeadroom;
    const float baseCenterY = capsuleTop + m_capsulePadY + m_baseIconSize * 0.5f;

    m_separatorXs.clear();
    float cursorX = capsuleLeft + (capsuleW - contentWidth) * 0.5f;
    for (size_t i = 0; i < count; ++i) {
        if (i > 0) {
            if (m_items[i].section != m_items[i - 1].section) {
                m_separatorXs.push_back(cursorX + m_separatorGap * 0.5f);
                cursorX += m_separatorGap;
            } else {
                cursorX += m_iconSpacing;
            }
        }
        float scaledSize = m_baseIconSize * m_items[i].scale.value;
        m_items[i].drawSize = scaledSize;
        if (m_isDraggingIcon && static_cast<int>(i) == m_dragIndex) {
            m_items[i].centerX = m_dragCursorDipX;
            m_items[i].centerY = baseCenterY - (scaledSize - m_baseIconSize) * 0.5f - 10.0f;
        } else {
            m_items[i].centerX = cursorX + scaledSize * 0.5f;
            m_items[i].centerY = baseCenterY - (scaledSize - m_baseIconSize) * 0.5f +
                                 m_items[i].liftY.value + m_items[i].clickBounce.value;
        }
        cursorX += scaledSize;
    }

    if (m_hoveredIndex >= 0 && static_cast<size_t>(m_hoveredIndex) < m_items.size()) {
        const auto& h = m_items[static_cast<size_t>(m_hoveredIndex)];
        m_tooltipText = h.name;
        m_tooltipAnchorX = h.centerX;
        m_tooltipAnchorY = h.centerY - h.drawSize * 0.5f - 10.0f;
    }
}

void DockWindow::SyncWindowBounds() {
    if (!m_overlayHwnd) {
        return;
    }
    if (m_overlayX == m_lastOverlayX && m_overlayY == m_lastOverlayY &&
        m_overlayW == m_lastOverlayW && m_overlayH == m_lastOverlayH) {
        return;
    }
    m_lastOverlayX = m_overlayX;
    m_lastOverlayY = m_overlayY;
    m_lastOverlayW = m_overlayW;
    m_lastOverlayH = m_overlayH;

    m_allowElevate = true;
    SetWindowPos(
        m_overlayHwnd,
        nullptr,
        m_overlayX,
        m_overlayY,
        m_overlayW,
        m_overlayH,
        SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    m_allowElevate = false;

    m_renderer.Resize(
        static_cast<UINT>(std::max(m_overlayW, 1)),
        static_cast<UINT>(std::max(m_overlayH, 1)),
        m_dpiScale);
}

bool DockWindow::StepAndRender(float dt) {
    if (!m_isVisible && m_opacity.value <= 0.005f) {
        return false;
    }

    bool animating = false;
    for (auto& item : m_items) {
        if (item.scale.Step(dt, 420.0f, 34.0f)) {
            animating = true;
        }
        if (item.liftY.Step(dt, 420.0f, 34.0f)) {
            animating = true;
        }
        if (item.clickBounce.Step(dt, 520.0f, 26.0f)) {
            animating = true;
        }
    }

    if (m_opacity.Step(dt, 300.0f, 32.0f)) {
        animating = true;
    }
    if (m_tooltipAlpha.Step(dt, 480.0f, 36.0f)) {
        animating = true;
    }

    UpdateLayoutMetrics(false);
    if (m_capsuleWidth.Step(dt, 460.0f, 38.0f)) {
        animating = true;
    }
    if (!animating && !m_dirty) {
        return false;
    }
    m_dirty = false;

    UpdateLayoutMetrics(false);
    SyncWindowBounds();

    const float overlayDipW = static_cast<float>(m_overlayW) / m_dpiScale;
    const float capsuleW = m_capsuleWidth.value;
    const float capsuleH = m_baseIconSize + m_capsulePadY * 2.0f;
    const float capsuleLeft = (overlayDipW - capsuleW) * 0.5f;
    const float capsuleTop = m_topHeadroom;

    DockRenderState state{};
    state.capsuleRect = D2D1::RectF(capsuleLeft, capsuleTop, capsuleLeft + capsuleW, capsuleTop + capsuleH);
    state.capsuleScreenLeftPx = static_cast<float>(m_backdropX);
    state.capsuleScreenTopPx = static_cast<float>(m_backdropY);
    state.capsuleRadius = m_capsuleRadius;
    state.baseIconSize = m_baseIconSize;
    state.globalOpacity = m_opacity.value * m_userOpacity;
    state.isLightTheme = m_isLightTheme;
    state.isDragHovering = m_isDragHovering;
    state.separatorXs = m_separatorXs;
    state.tooltipText = m_tooltipText;
    state.tooltipAnchorX = m_tooltipAnchorX;
    state.tooltipAnchorY = m_tooltipAnchorY;
    state.tooltipAlpha = std::clamp(m_tooltipAlpha.value, 0.0f, 1.0f);
    state.icons.reserve(m_items.size());

    for (size_t i = 0; i < m_items.size(); ++i) {
        DockRenderIcon ri{};
        ri.bitmap = m_items[i].bitmap;
        ri.builtin = m_items[i].builtin;
        ri.centerX = m_items[i].centerX;
        ri.centerY = m_items[i].centerY;
        ri.drawSize = m_items[i].drawSize;
        ri.opacity = 1.0f;
        ri.isRunning = m_items[i].isRunning;
        ri.isHovered = (static_cast<int>(i) == m_hoveredIndex);
        state.icons.push_back(ri);
    }

    HRESULT hr = m_renderer.Render(state);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == D2DERR_RECREATE_TARGET) {
        if (m_ctx) {
            m_ctx->HandleDeviceLost();
        }
        return false;
    }

    return animating;
}

void DockWindow::SetVisibleForFullscreen(bool visible) {
    if (!m_overlayHwnd) {
        return;
    }
    m_isVisible = visible;
    if (!visible) {
        ClearHoverTargets();
        ShowWindow(m_overlayHwnd, SW_HIDE);
        m_opacity.Snap(0.0f);
    } else {
        m_opacity.Snap(0.0f);
        m_opacity.target = 1.0f;
        ShowWindow(m_overlayHwnd, SW_SHOWNOACTIVATE);
        EnsureTopmostOverDesktop();
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
    }
}

void DockWindow::EnsureTopmostOverDesktop() {
    if (!m_isVisible || !m_overlayHwnd) {
        return;
    }
    m_allowElevate = true;
    SetWindowPos(m_overlayHwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    m_allowElevate = false;
}

void DockWindow::RefreshTheme(bool isLightTheme) {
    m_isLightTheme = isLightTheme;
    m_dirty = true;
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

void DockWindow::RefreshDisplayGeometry() {
    if (!m_overlayHwnd) {
        return;
    }
    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hMon, &mi)) {
        m_workArea = mi.rcWork;
        m_monitorArea = mi.rcMonitor;
    }
    m_dpiScale = static_cast<float>(GetDpiForWindow(m_overlayHwnd)) / 96.0f;
    m_lastOverlayW = 0;
    m_lastOverlayH = 0;
    m_lastBackdropW = 0;
    m_lastBackdropH = 0;
    UpdateLayoutMetrics(true);
    SyncWindowBounds();
    m_dirty = true;
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

void DockWindow::ApplyAppearanceConfig() {
    if (!m_ctx || !m_overlayHwnd) {
        return;
    }
    const auto& cfg = m_ctx->ConfigMgr().Config();
    m_baseIconSize = std::clamp(cfg.iconSize, 32.0f, 72.0f);
    m_maxScale = std::clamp(cfg.maxScale, 1.15f, 1.8f);
    m_capsuleRadius = std::clamp(cfg.dockCornerRadius, 8.0f, 28.0f);
    m_userOpacity = std::clamp(cfg.dockOpacity, 0.35f, 1.0f);
    m_lastOverlayW = 0;
    m_lastOverlayH = 0;
    m_lastBackdropW = 0;
    m_lastBackdropH = 0;
    UpdateLayoutMetrics(true);
    SyncWindowBounds();
    m_dirty = true;
    m_ctx->RequestFrame();
}

void DockWindow::OnDeviceLost() {
    m_renderer.Shutdown();
}

void DockWindow::OnDeviceRestored() {
    if (!m_ctx || !m_overlayHwnd) {
        return;
    }
    m_renderer.Initialize(
        m_ctx->Graphics(),
        m_overlayHwnd,
        static_cast<UINT>(std::max(m_overlayW, 1)),
        static_cast<UINT>(std::max(m_overlayH, 1)),
        m_dpiScale);
}

void DockWindow::UpdateHoverTargets(float mouseDipX, float mouseDipY) {
    if (!m_isHovering && m_callbacks.onHoverEntered) {
        m_callbacks.onHoverEntered();
    }
    m_isHovering = true;
    m_hoveredIndex = HitTestIcon(mouseDipX, mouseDipY);
    m_tooltipAlpha.target = (m_hoveredIndex >= 0) ? 1.0f : 0.0f;

    // 高斯波浪悬停放大曲线（相邻图标丝滑联动）
    const float sigma = m_baseIconSize * 1.42f;
    const float invTwoSigmaSq = 1.0f / (2.0f * sigma * sigma);
    const float extraScale = m_maxScale - 1.0f;

    for (auto& item : m_items) {
        float dx = mouseDipX - item.centerX;
        float influence = std::exp(-(dx * dx) * invTwoSigmaSq);
        item.scale.target = 1.0f + extraScale * influence;
        item.liftY.target = -10.0f * influence;
    }

    m_dirty = true;
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

void DockWindow::ClearHoverTargets() {
    m_isHovering = false;
    m_hoveredIndex = -1;
    m_trackingMouse = false;
    m_tooltipAlpha.target = 0.0f;
    for (auto& item : m_items) {
        item.scale.target = 1.0f;
        item.liftY.target = 0.0f;
    }
    m_dirty = true;
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

int DockWindow::HitTestIcon(float dipX, float dipY) const {
    for (size_t i = 0; i < m_items.size(); ++i) {
        float half = m_items[i].drawSize * 0.5f + 4.0f;
        if (dipX >= m_items[i].centerX - half && dipX <= m_items[i].centerX + half &&
            dipY >= m_items[i].centerY - half && dipY <= m_items[i].centerY + half + 8.0f) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool DockWindow::IsPointInInteractiveArea(float dipX, float dipY) const {
    if (HitTestIcon(dipX, dipY) >= 0) {
        return true;
    }
    const float overlayDipW = static_cast<float>(m_overlayW) / m_dpiScale;
    const float capsuleW = m_capsuleWidth.value;
    const float capsuleH = m_baseIconSize + m_capsulePadY * 2.0f;
    const float capsuleLeft = (overlayDipW - capsuleW) * 0.5f;
    const float capsuleTop = m_topHeadroom;
    return dipX >= capsuleLeft && dipX <= capsuleLeft + capsuleW &&
           dipY >= capsuleTop && dipY <= capsuleTop + capsuleH;
}

void DockWindow::ShowIconContextMenu(int index, POINT screenPt) {
    HMENU hMenu = CreatePopupMenu();
    if (!hMenu) {
        return;
    }

    const bool hasIcon = (index >= 0 && static_cast<size_t>(index) < m_items.size());
    if (hasIcon) {
        const size_t uidx = static_cast<size_t>(index);
        const auto kind = m_items[uidx].kind;
        if (kind == DockItemKind::RecycleBin) {
            AppendMenuW(hMenu, MF_STRING, kMenuIdOpenRecycle, L"打开回收站");
            AppendMenuW(hMenu, MF_STRING, kMenuIdEmptyRecycle, L"清空回收站");
            AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(hMenu, MF_STRING, kMenuIdUnpin, L"从 Dock 移除");
        } else if (kind == DockItemKind::Launchpad || kind == DockItemKind::Settings || kind == DockItemKind::ControlCenter) {
            AppendMenuW(hMenu, MF_STRING, kMenuIdLaunchNew, L"打开");
            AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(hMenu, MF_STRING, kMenuIdUnpin, L"从 Dock 移除");
        } else if (kind == DockItemKind::PinnedFolder) {
            AppendMenuW(hMenu, MF_STRING, kMenuIdLaunchNew, L"打开文件夹");
            AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(hMenu, MF_STRING, kMenuIdMoveLeft, L"向左移动");
            AppendMenuW(hMenu, MF_STRING, kMenuIdMoveRight, L"向右移动");
            AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(hMenu, MF_STRING, kMenuIdUnpin, L"从 Dock 移除");
        } else if (kind == DockItemKind::RunningApp) {
            AppendMenuW(hMenu, MF_STRING, kMenuIdLaunchNew, L"打开新实例");
            AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(hMenu, MF_STRING, kMenuIdPinToDock, L"固定到 Dock");
            AppendMenuW(hMenu, MF_STRING, kMenuIdUnpin, L"从 Dock 移除");
        } else {
            AppendMenuW(hMenu, MF_STRING, kMenuIdLaunchNew, L"打开新实例");
            AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(hMenu, MF_STRING, kMenuIdMoveLeft, L"向左移动");
            AppendMenuW(hMenu, MF_STRING, kMenuIdMoveRight, L"向右移动");
            AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(hMenu, MF_STRING, kMenuIdUnpin, L"从 Dock 移除");
        }
        AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    }

    AppendMenuW(hMenu, MF_STRING, kMenuIdAddApp, L"添加应用到 Dock...");
    AppendMenuW(hMenu, MF_STRING, kMenuIdAddFolder, L"添加文件夹到 Dock...");

    if (m_ctx) {
        const auto& cfg = m_ctx->ConfigMgr().Config();
        if (!cfg.dockShowLaunchpad || !cfg.dockShowSettings || !cfg.dockShowControlCenter || !cfg.dockShowRecycleBin) {
            AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(hMenu, MF_STRING, kMenuIdRestoreBuiltins, L"恢复隐藏的内置图标");
        }
    }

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

    if (cmd == kMenuIdAddApp && m_callbacks.onAddAppDialog) {
        m_callbacks.onAddAppDialog();
        return;
    }
    if (cmd == kMenuIdAddFolder && m_callbacks.onAddFolderDialog) {
        m_callbacks.onAddFolderDialog();
        return;
    }
    if (cmd == kMenuIdRestoreBuiltins && m_callbacks.onRestoreBuiltins) {
        m_callbacks.onRestoreBuiltins();
        return;
    }
    if (!hasIcon) {
        return;
    }
    const size_t uidx = static_cast<size_t>(index);
    if (cmd == kMenuIdLaunchNew && m_callbacks.onIconActivated) {
        m_callbacks.onIconActivated(uidx, true);
    } else if (cmd == kMenuIdUnpin && m_callbacks.onIconUnpinned) {
        m_callbacks.onIconUnpinned(uidx);
    } else if (cmd == kMenuIdPinToDock && m_callbacks.onIconPinned) {
        m_callbacks.onIconPinned(uidx);
    } else if (cmd == kMenuIdMoveLeft && m_callbacks.onMoveIcon) {
        m_callbacks.onMoveIcon(uidx, true);
    } else if (cmd == kMenuIdMoveRight && m_callbacks.onMoveIcon) {
        m_callbacks.onMoveIcon(uidx, false);
    } else if (cmd == kMenuIdOpenRecycle && m_callbacks.onIconActivated) {
        m_callbacks.onIconActivated(uidx, false);
    } else if (cmd == kMenuIdEmptyRecycle && m_callbacks.onEmptyRecycleBin) {
        m_callbacks.onEmptyRecycleBin();
    }
}

LRESULT CALLBACK DockWindow::BackdropWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    return GlassBackdrop::HandleBackdropMessage(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK DockWindow::OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    DockWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<DockWindow*>(cs->lpCreateParams);
        if (self) {
            self->m_overlayHwnd = hwnd;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<DockWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self) {
        return self->HandleOverlayMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT DockWindow::HandleOverlayMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_WINDOWPOSCHANGING: {
        auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
        if (wp && !m_allowElevate) {
            wp->flags |= SWP_NOZORDER;
        }
        return 0;
    }

    case WM_NCHITTEST: {
        POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ScreenToClient(m_overlayHwnd, &pt);
        float dipX = static_cast<float>(pt.x) / m_dpiScale;
        float dipY = static_cast<float>(pt.y) / m_dpiScale;
        if (IsPointInInteractiveArea(dipX, dipY)) {
            return HTCLIENT;
        }
        return HTTRANSPARENT;
    }

    case WM_LBUTTONDOWN: {
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        int idx = HitTestIcon(dipX, dipY);
        if (idx >= 0 && static_cast<size_t>(idx) < m_items.size()) {
            const auto kind = m_items[static_cast<size_t>(idx)].kind;
            if (kind == DockItemKind::PinnedApp || kind == DockItemKind::PinnedFolder) {
                m_pressIndex = idx;
                m_pressDipX = dipX;
                m_isDraggingIcon = false;
                m_dragIndex = -1;
                SetCapture(m_overlayHwnd);
            }
        }
        return 0;
    }

    case WM_MOUSEMOVE: {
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

        if (m_pressIndex >= 0 && (wParam & MK_LBUTTON) != 0) {
            if (!m_isDraggingIcon && std::fabs(dipX - m_pressDipX) > 6.0f) {
                m_isDraggingIcon = true;
                m_dragIndex = m_pressIndex;
                m_tooltipAlpha.target = 0.0f;
            }
            if (m_isDraggingIcon && m_dragIndex >= 0 && static_cast<size_t>(m_dragIndex) < m_items.size()) {
                m_dragCursorDipX = dipX;
                const auto dragKind = m_items[static_cast<size_t>(m_dragIndex)].kind;
                // 实时跨槽交换，做到丝滑跟手排序
                if (m_dragIndex > 0 &&
                    m_items[static_cast<size_t>(m_dragIndex - 1)].kind == dragKind &&
                    dipX < m_items[static_cast<size_t>(m_dragIndex - 1)].centerX) {
                    const size_t fromIdx = static_cast<size_t>(m_dragIndex);
                    const size_t toIdx = fromIdx - 1;
                    std::swap(m_items[fromIdx], m_items[toIdx]);
                    m_dragIndex = static_cast<int>(toIdx);
                    if (m_callbacks.onIconReordered) {
                        m_callbacks.onIconReordered(fromIdx, toIdx);
                    }
                } else if (static_cast<size_t>(m_dragIndex + 1) < m_items.size() &&
                           m_items[static_cast<size_t>(m_dragIndex + 1)].kind == dragKind &&
                           dipX > m_items[static_cast<size_t>(m_dragIndex + 1)].centerX) {
                    const size_t fromIdx = static_cast<size_t>(m_dragIndex);
                    const size_t toIdx = fromIdx + 1;
                    std::swap(m_items[fromIdx], m_items[toIdx]);
                    m_dragIndex = static_cast<int>(toIdx);
                    if (m_callbacks.onIconReordered) {
                        m_callbacks.onIconReordered(fromIdx, toIdx);
                    }
                }
                for (size_t i = 0; i < m_items.size(); ++i) {
                    m_items[i].scale.target = (static_cast<int>(i) == m_dragIndex) ? 1.18f : 1.0f;
                    m_items[i].liftY.target = (static_cast<int>(i) == m_dragIndex) ? -10.0f : 0.0f;
                }
                m_dirty = true;
                if (m_ctx) {
                    m_ctx->RequestFrame();
                }
                return 0;
            }
        }
        UpdateHoverTargets(dipX, dipY);
        return 0;
    }

    case WM_MOUSELEAVE:
        if (!m_isDraggingIcon) {
            ClearHoverTargets();
        }
        return 0;

    case WM_CAPTURECHANGED:
        m_pressIndex = -1;
        m_isDraggingIcon = false;
        m_dragIndex = -1;
        return 0;

    case WM_LBUTTONUP: {
        if (GetCapture() == m_overlayHwnd) {
            ReleaseCapture();
        }
        if (m_isDraggingIcon) {
            m_isDraggingIcon = false;
            m_dragIndex = -1;
            m_pressIndex = -1;
            m_dirty = true;
            if (m_ctx) {
                m_ctx->RequestFrame();
            }
            return 0;
        }
        m_pressIndex = -1;
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        int idx = HitTestIcon(dipX, dipY);
        if (idx >= 0 && static_cast<size_t>(idx) < m_items.size()) {
            m_items[static_cast<size_t>(idx)].clickBounce.velocity = -180.0f;
            if (m_ctx) {
                m_ctx->RequestFrame();
            }
            if (m_callbacks.onIconActivated) {
                m_callbacks.onIconActivated(static_cast<size_t>(idx), false);
            }
        }
        return 0;
    }

    case WM_RBUTTONUP: {
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        int idx = HitTestIcon(dipX, dipY);
        if (idx >= 0 || IsPointInInteractiveArea(dipX, dipY)) {
            POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ClientToScreen(m_overlayHwnd, &pt);
            ShowIconContextMenu(idx, pt);
        }
        return 0;
    }

    case WM_DROPFILES: {
        HDROP hDrop = reinterpret_cast<HDROP>(wParam);
        POINT dropPt{};
        DragQueryPoint(hDrop, &dropPt);
        const float dropDipX = static_cast<float>(dropPt.x) / m_dpiScale;
        int insertAtPinned = -1;
        int pinnedSeen = 0;
        for (const auto& it : m_items) {
            if (it.kind == DockItemKind::PinnedApp) {
                if (insertAtPinned < 0 && dropDipX < it.centerX) {
                    insertAtPinned = pinnedSeen;
                }
                ++pinnedSeen;
            }
        }
        if (insertAtPinned < 0) {
            insertAtPinned = pinnedSeen;
        }

        UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
        std::vector<std::wstring> paths;
        paths.reserve(count);
        for (UINT i = 0; i < count; ++i) {
            UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
            if (len > 0) {
                std::wstring buf(len + 1, L'\0');
                DragQueryFileW(hDrop, i, buf.data(), len + 1);
                buf.resize(len);
                paths.push_back(std::move(buf));
            }
        }
        DragFinish(hDrop);
        m_isDragHovering = false;
        if (!paths.empty() && m_callbacks.onFilesDropped) {
            m_callbacks.onFilesDropped(paths, insertAtPinned);
        }
        return 0;
    }

    case WM_DPICHANGED: {
        UINT newDpi = HIWORD(wParam);
        m_dpiScale = static_cast<float>(newDpi) / 96.0f;
        RefreshDisplayGeometry();
        return 0;
    }

    default:
        return DefWindowProcW(m_overlayHwnd, msg, wParam, lParam);
    }
}

} // namespace lg
