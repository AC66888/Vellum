#pragma once

#include <windows.h>
#include <functional>
#include <string>
#include <vector>

#include "modules/dock/DockRenderer.h"
#include "modules/dock/SpringAnimator.h"

namespace lg {

class AppContext;

enum class DockItemKind {
    Launchpad = 0,
    PinnedApp = 1,
    RunningApp = 2,
    PinnedFolder = 3,
    Settings = 4,
    ControlCenter = 5,
    RecycleBin = 6
};

struct DockIconViewModel {
    std::wstring name;
    std::wstring targetPath;
    ID2D1Bitmap1* bitmap = nullptr;
    DockBuiltinIcon builtin = DockBuiltinIcon::None;
    DockItemKind kind = DockItemKind::PinnedApp;
    int section = 0; // 0=应用区, 1=工具区, 2=回收站区
    int configIndex = -1;
    bool isRunning = false;

    SpringValue scale{ 1.0f, 1.0f, 0.0f };
    SpringValue liftY{ 0.0f, 0.0f, 0.0f };
    SpringValue clickBounce{ 0.0f, 0.0f, 0.0f };
    float centerX = 0.0f;
    float centerY = 0.0f;
    float drawSize = 48.0f;
};

class DockWindow {
public:
    struct Callbacks {
        std::function<void(size_t index, bool forceNewInstance)> onIconActivated;
        std::function<void(size_t index)> onIconUnpinned;
        std::function<void(size_t index)> onIconPinned;
        std::function<void(size_t index, bool moveLeft)> onMoveIcon;
        std::function<void(size_t fromIndex, size_t toIndex)> onIconReordered;
        std::function<void()> onAddAppDialog;
        std::function<void()> onAddFolderDialog;
        std::function<void()> onEmptyRecycleBin;
        std::function<void()> onRestoreBuiltins;
        std::function<void()> onHoverEntered;
        std::function<void(const std::vector<std::wstring>& paths, int insertAtPinnedIndex)> onFilesDropped;
    };

    DockWindow() = default;
    ~DockWindow();

    DockWindow(const DockWindow&) = delete;
    DockWindow& operator=(const DockWindow&) = delete;

    bool Create(AppContext& ctx, Callbacks callbacks);
    void Destroy();

    void SetItems(std::vector<DockIconViewModel> items);
    std::vector<DockIconViewModel>& Items() { return m_items; }

    bool StepAndRender(float dt);
    void SetVisibleForFullscreen(bool visible);
    void EnsureTopmostOverDesktop();
    void RefreshTheme(bool isLightTheme);
    void RefreshDisplayGeometry();
    void ApplyAppearanceConfig();
    bool IsCreated() const { return m_overlayHwnd != nullptr; }

    void OnDeviceLost();
    void OnDeviceRestored();

    ID2D1DeviceContext* DeviceContext() const { return m_renderer.DeviceContext(); }
    float DpiScale() const { return m_dpiScale; }

private:
    static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK BackdropWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    LRESULT HandleOverlayMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    void ApplyBackdropAcrylic(bool isLightTheme);
    void UpdateBackdropRoundRegion(int widthPx, int heightPx, int radiusPx);
    void UpdateLayoutMetrics(bool snapGeometry);
    void SyncWindowBounds();
    void UpdateHoverTargets(float mouseDipX, float mouseDipY);
    void ClearHoverTargets();
    int HitTestIcon(float dipX, float dipY) const;
    bool IsPointInInteractiveArea(float dipX, float dipY) const;
    void ShowIconContextMenu(int index, POINT screenPt);

    AppContext* m_ctx = nullptr;
    Callbacks m_callbacks;

    HWND m_backdropHwnd = nullptr;
    HWND m_overlayHwnd = nullptr;
    DockRenderer m_renderer;

    std::vector<DockIconViewModel> m_items;
    std::vector<float> m_separatorXs;
    float m_dpiScale = 1.0f;
    bool m_isLightTheme = false;
    bool m_isVisible = true;
    bool m_trackingMouse = false;
    bool m_isHovering = false;
    bool m_isDragHovering = false;
    bool m_allowElevate = false;
    bool m_dirty = true;
    int m_hoveredIndex = -1;
    int m_pressIndex = -1;
    float m_pressDipX = 0.0f;
    bool m_isDraggingIcon = false;
    int m_dragIndex = -1;
    float m_dragCursorDipX = 0.0f;

    // 布局参数（DIP）
    float m_baseIconSize = 48.0f;
    float m_maxScale = 1.45f;
    float m_capsuleRadius = 20.0f;
    float m_userOpacity = 1.0f;
    float m_iconSpacing = 10.0f;
    float m_separatorGap = 16.0f;
    float m_capsulePadX = 14.0f;
    float m_capsulePadY = 9.0f;
    float m_topHeadroom = 72.0f;
    float m_bottomHeadroom = 20.0f;
    float m_sideHeadroom = 36.0f;

    SpringValue m_capsuleWidth{ 260.0f, 260.0f, 0.0f };
    SpringValue m_opacity{ 1.0f, 1.0f, 0.0f };
    SpringValue m_tooltipAlpha{ 0.0f, 0.0f, 0.0f };
    std::wstring m_tooltipText;
    float m_tooltipAnchorX = 0.0f;
    float m_tooltipAnchorY = 0.0f;

    RECT m_workArea{};
    RECT m_monitorArea{};
    int m_overlayX = 0;
    int m_overlayY = 0;
    int m_overlayW = 0;
    int m_overlayH = 0;
    int m_lastOverlayX = 0;
    int m_lastOverlayY = 0;
    int m_lastOverlayW = 0;
    int m_lastOverlayH = 0;
    int m_backdropX = 0;
    int m_backdropY = 0;
    int m_backdropW = 0;
    int m_backdropH = 0;
    int m_lastBackdropW = 0;
    int m_lastBackdropH = 0;
};

} // namespace lg
