#pragma once

#include <windows.h>
#include <dwmapi.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <wrl/client.h>
#include <atomic>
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

// 停靠边：决定主轴方向、放大方向与贴边锚点
enum class DockEdge {
    Bottom = 0,
    Top = 1,
    Left = 2,
    Right = 3
};

inline bool IsVerticalEdge(DockEdge edge) {
    return edge == DockEdge::Left || edge == DockEdge::Right;
}

inline DockEdge ClampDockEdge(int value) {
    switch (value) {
    case 1: return DockEdge::Top;
    case 2: return DockEdge::Left;
    case 3: return DockEdge::Right;
    default: return DockEdge::Bottom;
    }
}

// 悬停预览卡片（独立 DirectComposition 液态玻璃浮窗 + 硬件 DWM 实时缩略图）
struct DockPreviewCard {
    HWND window = nullptr;
    HTHUMBNAIL thumb = nullptr;
    std::wstring title;
    int idx = 0;
    D2D1_RECT_F cardRect{};
    D2D1_RECT_F closeRect{};
    D2D1_RECT_F thumbRect{};
};

struct DockIconViewModel {
    std::wstring name;
    std::wstring targetPath;
    std::wstring groupKey;
    ID2D1Bitmap1* bitmap = nullptr;
    DockBuiltinIcon builtin = DockBuiltinIcon::None;
    DockItemKind kind = DockItemKind::PinnedApp;
    int section = 0; // 0=应用区, 1=工具区, 2=回收站区
    int configIndex = -1;
    bool isRunning = false;
    bool isFlashing = false;
    int windowCount = 0;    // 该应用当前打开的窗口数（>1 时图标右上角显示徽章）

    SpringValue scale{ 1.0f, 1.0f, 0.0f };
    SpringValue liftY{ 0.0f, 0.0f, 0.0f };
    SpringValue clickBounce{ 0.0f, 0.0f, 0.0f };
    float centerX = 0.0f;
    float centerY = 0.0f;
    float drawSize = 48.0f;
    D2D1_RECT_F renderedRect{}; // 单一数据源命中矩形（含鱼眼放大与抬升偏移后的最终绘制区）
};

class DockWindow;

// OLE 拖放目标：提供拖动过程中的实时坐标，用于在插入位置开缝
class DockDropTarget final : public IDropTarget {
public:
    explicit DockDropTarget(DockWindow* owner) : m_owner(owner) {}

    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override;
    IFACEMETHODIMP_(ULONG) AddRef() override;
    IFACEMETHODIMP_(ULONG) Release() override;

    IFACEMETHODIMP DragEnter(IDataObject* dataObj, DWORD keyState, POINTL pt, DWORD* effect) override;
    IFACEMETHODIMP DragOver(DWORD keyState, POINTL pt, DWORD* effect) override;
    IFACEMETHODIMP DragLeave() override;
    IFACEMETHODIMP Drop(IDataObject* dataObj, DWORD keyState, POINTL pt, DWORD* effect) override;

private:
    ~DockDropTarget() = default;
    LONG m_ref = 1;
    DockWindow* m_owner = nullptr;
};

class DockWindow {
public:
    struct Callbacks {
        std::function<void(size_t index, bool forceNewInstance)> onIconActivated;
        std::function<void(size_t index)> onIconUnpinned;
        std::function<void(size_t index)> onIconPinned;
        std::function<void(size_t index, bool moveLeft)> onMoveIcon;
        std::function<void(size_t fromIndex, size_t toIndex)> onIconReordered;
    // 拖动结束时一次性提交顺序（拖动过程中只动 UI，不落盘，避免每跨一个图标就写一次配置）
    std::function<void()> onReorderCommitted;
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
    void ToggleSummon();
    bool IsCreated() const { return m_overlayHwnd != nullptr; }

    void OnDeviceLost();
    void OnDeviceRestored();

    ID2D1DeviceContext* DeviceContext() const { return m_renderer.DeviceContext(); }
    float DpiScale() const { return m_dpiScale; }

private:
    static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK HitWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK BackdropWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    LRESULT HandleOverlayMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    void ApplyBackdropAcrylic(bool isLightTheme);
    void UpdateBackdropRoundRegion(int widthPx, int heightPx, int radiusPx);
    void UpdateLayoutMetrics(bool snapGeometry);
    void SyncWindowBounds();
    void SyncHitWindowRegion(bool force = false);
    void UpdateHoverTargets(float mouseDipX, float mouseDipY);
    void ClearHoverTargets();
    int HitTestIcon(float dipX, float dipY) const;
    bool IsPointInInteractiveArea(float dipX, float dipY) const;
    void ShowIconContextMenu(int index, POINT screenPt);
    float MagnificationAt(float distanceDip) const;
    void LoadAppearanceFromConfig();
    void UpdateAutoHide(float dt);

public:
    // 供 DockDropTarget 与启动台同进程拖拽回调
    void OnOleDragOver(POINTL pt);
    void OnOleDragLeave();
    void OnOleDrop(IDataObject* dataObj, POINTL pt);
    bool HandleExternalDragMove(POINT screenPt);
    void HandleExternalDragLeave();
    int ResolvePinnedInsertIndex() const;
    bool GetIconScreenCenterByExe(const std::wstring& exeNameLower, POINT& out) const;
    POINT GetCapsuleScreenCenter() const;

private:
    void ComputeDropIndex(float dipX, float dipY);

    // 悬停预览画廊（独立液态玻璃浮窗 + 180ms 全屏大屏 Peek + 50ms 联合安全区状态机）
    static constexpr UINT kMsgSmartHideRecheck = WM_APP + 260;
    static constexpr UINT kMsgDockPreviewReady = WM_APP + 261;
    std::shared_ptr<std::atomic<uint64_t>> m_previewReqSeq = std::make_shared<std::atomic<uint64_t>>(0);
    static constexpr UINT_PTR kTimerDockPreviewGuard = 6101;
    static constexpr UINT_PTR kTimerDockPeekShow = 6102;
    static constexpr UINT_PTR kTimerSmartEdgePoll = 6103;
    static constexpr UINT_PTR kTimerSmartLeave = 6104;
    static constexpr UINT_PTR kTimerAutoHidePoll = 6105;
    void InstallSmartHideHooks();
    void UninstallSmartHideHooks();
    void EvaluateSmartHide();
    static void CALLBACK SmartHideWinEventProc(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD);
    void UpdatePreview(float dt);
    void StartPreview(int iconIndex);
    void ClosePreview();
    void ClearPreviewCards();
    void RenderDockPreviewPopup();
    void ShowDockAeroPeek(HWND targetHwnd);
    void HideDockAeroPeek();
    static LRESULT CALLBACK PreviewPopupWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK DockPeekWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    float PreviewCardHeight(size_t count) const;
    int HitTestPreviewCard(float dipX, float dipY) const;
    float PreviewAcrossExtent() const;   // 独立浮窗模式恒为 0，不再撑大 Dock Overlay

    AppContext* m_ctx = nullptr;
    Callbacks m_callbacks;

    HWND m_backdropHwnd = nullptr;
    HWND m_overlayHwnd = nullptr;
    HWND m_hitHwnd = nullptr;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_hitDcompTarget;
    RECT m_lastHitCapPx{};
    int m_lastHitCapR = 0;
    bool m_lastHitHoverExpanded = false;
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
    float m_mouseDipX = 0.0f;
    float m_mouseDipY = 0.0f;
    int m_pressIndex = -1;
    float m_pressDipX = 0.0f;
    float m_pressDipY = 0.0f;
    bool m_isDraggingIcon = false;
    bool m_dragCommitted = false;
    bool m_dragOrderDirty = false;
    int m_lastSetX = INT_MIN;
    int m_lastSetY = INT_MIN;
    int m_lastSetW = -1;
    int m_lastSetH = -1;
    int m_dragIndex = -1;
    float m_dragCursorDipX = 0.0f;   // 拖拽图标沿主轴的坐标（横向为 X、纵向为 Y）
    bool m_dragRemoving = false;     // 已拖出胶囊移除区

    // 悬停预览画廊（独立 DirectComposition 液态玻璃浮窗 + 全屏 Aero Peek）
    std::vector<DockPreviewCard> m_previewCards;
    HWND m_previewHwnd = nullptr;
    HWND m_previewOpenedFgHwnd = nullptr;
    ULONGLONG m_previewLeaveAt = 0;
    int m_previewPopupW = 0;
    int m_previewPopupH = 0;
    int m_previewHoverClose = -1;
    bool m_previewTrackingLeave = false;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_previewSwapChain;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_previewD2d;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_previewTargetBmp;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_previewDcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> m_previewDcompVisual;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_previewTitleFmt;

    HWND m_peekHwnd = nullptr;
    HTHUMBNAIL m_peekThumb = nullptr;
    HWND m_peekTargetHwnd = nullptr;
    HWND m_pendingPeekTargetHwnd = nullptr;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_peekSwapChain;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_peekD2d;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_peekTargetBmp;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_peekDcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> m_peekDcompVisual;

    int m_previewIndex = -1;          // 正在预览的 Dock 图标下标
    float m_previewHoverMs = 0.0f;    // 悬停累计时间
    float m_previewLeaveMs = 0.0f;    // 离开后的宽限计时
    bool m_previewOpen = false;
    int m_previewHoverCard = -1;
    SpringValue m_previewAlpha{ 0.0f, 0.0f, 0.0f };

    // 外部拖放开缝
    DockDropTarget* m_dropTarget = nullptr;
    int m_dropIndex = -1;                          // 插入位置（0..count）
    SpringValue m_dropGap{ 0.0f, 0.0f, 0.0f };     // 开缝宽度（DIP）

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
    float m_bottomHeadroom = 30.0f;   // 与系统任务栏拉开距离，避免贴边抢鼠标
    float m_sideHeadroom = 36.0f;

    // 停靠与外观（对齐 Lume）
    DockEdge m_edge = DockEdge::Bottom;
    float m_reach = 2.8f;
    int m_positionMode = 0;
    float m_positionOffset = 0.0f;
    bool m_reflection = false;
    float m_reflectionRatio = 50.0f;
    bool m_autoHide = false;             // 贴边自动隐藏
    bool m_oleInitialized = false;
    bool m_externalDragLocked = false;   // 桌面 OLE / 启动台拖拽期间锁定 Dock 可见
    bool m_smartObstructed = false;      // 智能避让：当前有最大化或贴底窗口与 Dock 重叠
    bool m_smartSummoned = false;        // 智能避让：光标触底 90ms 临时唤出中
    ULONGLONG m_edgeTouchAt = 0;         // 非拦截式底边触碰计时（绝不吞噬截图按钮点击）
    ULONGLONG m_smartLeaveAt = 0;
    HWINEVENTHOOK m_hookSmartFg = nullptr;
    HWINEVENTHOOK m_hookSmartMoveEnd = nullptr;
    HWINEVENTHOOK m_hookSmartLoc = nullptr;
    std::atomic<bool> m_smartHideQueued{ false };
    SpringValue m_hideShift{ 0.0f, 0.0f, 0.0f };   // 0=完全显示 1=完全移出
    bool m_summoned = false;
    float m_leaveGraceMs = 0.0f;

    // 由 UpdateLayoutMetrics 算出的局部几何（Overlay 内 DIP）
    float m_capsuleAlongStart = 0.0f;   // 胶囊在主轴方向的起点
    float m_capsuleAcrossStart = 0.0f;  // 胶囊在交叉轴方向的起点
    float m_capsuleThickness = 66.0f;   // 交叉轴厚度
    float m_layoutIconScale = 1.0f;     // 主轴放不下时的等比缩小系数（矩形对齐 Lume 的可用空间钳制）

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
