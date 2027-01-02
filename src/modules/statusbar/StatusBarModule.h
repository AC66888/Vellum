#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <wrl/client.h>

#include "core/IModule.h"
#include "core/BackdropCapture.h"
#include "core/LiquidGlassLensEffect.h"
#include "modules/control_center/AudioController.h"
#include "modules/control_center/BrightnessController.h"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace lg {

// 原生 Windows 11 任务栏液态玻璃美化模块：
// 1. 通过官方 XAML Diagnostics 接口（TaskbarTap.dll）将原生 XAML BackgroundFill / BackgroundStroke 设为全透明
//    （零函数挂钩、零 SetWindowRgn 裁剪、退出或异常崩溃 1ms 内自动 100% 还原）
// 2. 在 Shell_TrayWnd 正后方（Z 序紧贴其下 + WS_EX_LAYERED|WS_EX_TRANSPARENT 彻底穿透）渲染苹果级高通透液态玻璃胶囊
//    绝不遮挡任务栏任何区域，彻底消除任务栏卡死与点不动应用的问题
class StatusBarModule final : public IModule {
public:
    StatusBarModule() = default;
    ~StatusBarModule() override;

    std::wstring_view Name() const override { return L"TaskbarGlass"; }
    bool Init(AppContext& ctx) override;
    void Shutdown() override;

    void OnFullscreenChanged(bool isFullscreen) override;
    void OnDesktopShown() override;
    void OnThemeChanged(bool isLightTheme) override;
    void OnThemePresetChanged(const std::string& preset) override;
    void OnDisplayChanged() override;
    void OnExplorerRestarted() override;
    void OnDeviceLost() override;
    void OnDeviceRestored() override;
    bool OnRenderFrame(float dt) override;

    bool IsEnabled() const { return m_enabled; }
    void SetEnabled(bool enabled);
    LiquidGlassLensEffect& LensEffect() { return m_lensEffect; }
    void RequestLensRedraw();

private:
    static constexpr UINT kMsgAudioChanged = WM_APP + 241;
    static constexpr UINT kMsgAppBarNotify = WM_APP + 242;
    static constexpr UINT kMsgBrightnessChanged = WM_APP + 243;
    static constexpr UINT kMsgCloseDuoPopup = WM_APP + 244;
    static constexpr UINT kMsgFullscreenWinSummon = WM_APP + 245;
    static constexpr UINT kMsgFullscreenWinDismiss = WM_APP + 246;
    static constexpr UINT_PTR kTimerInitSync = 5201;
    static constexpr UINT_PTR kTimerBarTick = 5202;
    static constexpr UINT_PTR kTimerIslandAnim = 5203;
    static constexpr UINT_PTR kTimerDuoAnim = 5204;
    static constexpr UINT_PTR kTimerDuoPoll = 5205;
    static constexpr UINT_PTR kTimerPreviewShow = 5207;
    static constexpr UINT_PTR kTimerPreviewHide = 5208;
    static constexpr UINT_PTR kTimerPeekShow = 5209;
    static constexpr UINT_PTR kTimerDuoHoverGuard = 5210;
    static constexpr UINT_PTR kTimerTrayOverflowCleanup = 5211;
    static constexpr UINT_PTR kTimerPreviewGuard = 5212;
    static constexpr UINT_PTR kTimerAsyncBarRefresh = 5220;
    static constexpr UINT_PTR kTimerPwaIconRecheck = 5221;
    static constexpr UINT_PTR kTimerAutoHidePoll = 5222;

    static LRESULT CALLBACK GlassBgWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK BarHitWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleGlassBgMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    void SyncBarHitWindow(bool force = false);

    void ApplyToSystemTaskbars();
    void RestoreSystemTaskbars();
    void ApplySingleTaskbar(HWND trayHwnd, bool isPrimary);
    void RestoreSingleTaskbar(HWND trayHwnd);

    void AttachTaskbarTap(HWND trayHwnd);
    void DetachTaskbarTap();

    bool CreateGlassBackdrop();
    void DestroyGlassBackdrop();
    bool CreateRenderResources();
    void ReleaseRenderResources();
    bool BindBackBuffer();
    bool EnsureLensTargets(UINT widthPx, UINT heightPx);
    void ReleaseLensTargets();
    void DrawForegroundHoveredIcon();
    void SyncAndRenderGlass(HWND trayHwnd);
    void RenderBarFrame();

    // ===== 自绘任务栏 =====
    // 原生 Shell_TrayWnd 在 Win11 上无法真正透明（跨进程改合成属性被拒，
    // 注入 explorer 后同进程调用返回成功但被 XAML 自己的底板盖住），
    // 所以隐藏它并自己画一条：玻璃底 + 运行中的应用图标 + 时钟。
    // 仅在 config.hideSystemTaskbar 打开时启用，否则完全回到原生任务栏。
    struct BarItem {
        HWND hwnd = nullptr;
        std::vector<HWND> windows;   // 归并同名/多开进程的全部可见顶层窗口
        std::wstring exe;
        std::wstring fullPath;
        std::wstring normKey;        // 用于拖拽排序持久化的归一化键
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> icon;
        D2D1_RECT_F rect{};
        bool isStart = false;        // 左侧开始键
        bool isPinned = false;       // 是否固定在任务栏
        bool isPwa = false;          // 是否独立 PWA 应用（如 Muse）
        int trayGlyph = 0;           // 1=音量 2=网络
        bool onRightSide = false;    // 排在时钟左侧
    };
    void RefreshBarItems();
    void TriggerAsyncBarRefresh();
    void ApplyBarSnapshot(void* rawState);
    void HandleShellWindowDestroyed(HWND hwnd);
    void DrawBarItems();
    void DrawBarStartGlyph(const D2D1_RECT_F& rect);
    void DrawBarTrayGlyph(const D2D1_RECT_F& rect, int glyph);
    void ActivateBarItem(int index);
    int HitTestBarItem(float dipX, float dipY) const;
    bool PointInRightIsland(int screenX, int screenY) const;
    void DrawBarClock(float dipW, float dipH, float padDip);
    void DrawUnifiedSegments();
    void SampleSystemMetrics();
    void UpdateBarMode();

    // ===== 双岛布局 =====
    // 左岛：开始键 + 应用；右岛：托盘 + 时间日期。
    // 中间留一段完全透明，让壁纸直接穿透，不再是通栏一条。
    float LeftIslandWidthDip() const;
    float RightIslandWidthDip(bool expanded) const;
    // 高透液态玻璃岛：内阴影模拟玻璃厚度，不用白描边
    void DrawIslandGlass(const D2D1_RECT_F& rect, float radius, float alpha);
    // 收起态组合徽标 <-> 展开态托盘列队的路径形变
    void DrawTrayMorph(float t);
    void UpdateRightIslandAnimation();

    std::vector<BarItem> m_barItems;
    int m_hoverItem = -1;
    bool m_barMode = false;

    // 左岛
    float m_barItemSizeDip = 40.0f;     // 按钮热区 40 DIP
    float m_barItemGapDip = 6.0f;    // 相邻图标水平间距 6
    D2D1_RECT_F m_leftPillLocal{};

    // 右岛
    D2D1_RECT_F m_rightPillLocal{};
    RECT m_rightPillScreen{};   // 右岛屏幕矩形（物理像素），悬停判定用它，避开 DIP 换算
    bool m_rightExpanded = false;
    float m_rightExpandT = 0.0f;        // 0 = 收起, 1 = 展开
    ULONGLONG m_rightHoverAt = 0;       // 悬停起始时刻（80ms 防误触）
    ULONGLONG m_rightLeaveAt = 0;       // 移出时刻（400ms 后收起）
    ULONGLONG m_lastAnimTick = 0;
    bool m_rightHovered = false;
    // 每个图标自己的悬停动画进度（0..1），用于 1.08 倍缩放
    std::vector<float> m_itemHoverT;
    ULONGLONG m_barRefreshTick = 0;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_barClockFormat;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_barDateFormat;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_barTrayFormat;
    bool m_imeChinese = true;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_barTextBrush;

    AppContext* m_ctx = nullptr;
    bool m_enabled = false;
    bool m_isLightTheme = false;
    bool m_fullscreenHidden = false;
    bool m_pendingFullscreenHide = false;
    bool m_firstFrameReady = false;
    bool m_tapAttached = false;
    DWORD m_tapExplorerPid = 0;
    HANDLE m_restoreEvent = nullptr;

    // 紧贴主任务栏正后方的纯穿透（WS_EX_LAYERED | WS_EX_TRANSPARENT）液态玻璃渲染窗口 + 三岛精准碰撞窗
    HWND m_glassBgHwnd = nullptr;
    HWND m_barHitHwnd = nullptr;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_barHitDcompTarget;
    int m_lastBarHitX = 0;
    int m_lastBarHitY = 0;
    int m_lastBarHitW = 0;
    int m_lastBarHitH = 0;
    RECT m_lastLeftPillPx{};
    RECT m_lastDuoPillPx{};
    RECT m_lastClockPillPx{};
    float m_dpiScale = 1.0f;
    // ===== 三岛分离布局（DIP）+ Lucent 单条融合胶囊布局 =====
    D2D1_RECT_F m_unifiedPillLocal{};
    D2D1_RECT_F m_searchPillLocal{};
    D2D1_RECT_F m_mediaPillLocal{};
    D2D1_RECT_F m_mediaPrevLocal{};
    D2D1_RECT_F m_mediaPlayLocal{};
    D2D1_RECT_F m_mediaNextLocal{};
    D2D1_RECT_F m_metricsPillLocal{};
    D2D1_RECT_F m_volumePillLocal{};
    D2D1_RECT_F m_trayChevronLocal{};
    int m_unifiedHoverZone = 0; // 0=无, 1=搜索, 2=上一首, 3=播放, 4=下一首, 5=音量, 6=托盘^, 7=时钟
    int m_cpuPercent = 0;
    int m_ramPercent = 0;
    ULONGLONG m_prevIdleTime = 0;
    ULONGLONG m_prevKernelTime = 0;
    ULONGLONG m_prevUserTime = 0;
    ULONGLONG m_lastMetricSampleMs = 0;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_unifiedSmallFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_unifiedSubFmt;
    D2D1_RECT_F m_duoPillLocal{};
    D2D1_RECT_F m_clockPillLocal{};
    RECT m_duoPillScreen{};
    // ===== 中岛动画（0.0 = 展开态, 1.0 = 收起态，支持任意时刻打断双向无缝衔接）=====
    bool  m_duoTargetExpanded = false;
    bool  m_duoAnimating = false;
    float m_duoMorphP = 1.0f;       // 当前形变进度：0=完全展开(256 DIP), 1=完全收起(52 DIP)
    float m_duoMorphFrom = 1.0f;    // 本次动画起始进度
    float m_duoAnimDurSec = 1.40f;  // 本次动画时长（收起 1.40s / 反向展开 0.55s，按剩余距离等比缩放）
    bool  m_barDirty = false;
    bool  m_hitRgnPendingSync = false;
    ULONGLONG m_lastBackdropUpdateMs = 0;
    float m_duoW = 52.0f;
    LARGE_INTEGER m_animStartQpc{};
    float m_animFromT = 0.0f;
    LARGE_INTEGER m_qpcFreq{};
    int m_bgWinX = 0;
    int m_bgWinY = 0;
    int m_lastDuoHitX = 0;
    int m_lastDuoHitY = 0;
    int m_lastDuoHitW = 0;
    int m_lastDuoHitH = 0;

    // ===== 中岛 Fluent 字体、悬停反馈（音频/亮度统一共享 AppContext 全局单例，绝不重复实例化）=====
    void SyncRealImeState();
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_duoFluentFormat;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_duoLightningFormat;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_badgeFormat;
    int m_duoHoverSlot = -1;
    float m_duoSlotHoverT[6]{};

    struct TrayOverflowEntry {
        std::wstring name;
        std::wstring automationId;
        std::wstring exePath;
        HWND targetHwnd = nullptr;
        UINT uID = 0;
        UINT uCallbackMessage = 0;
        UINT uVersion = 0;
        DWORD pid = 0;
        bool fromSpy = false;
        bool hasBgra = false;
        std::vector<uint8_t> iconBgra;
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> icon;
    };
    std::vector<TrayOverflowEntry> m_trayOverflowItems;
    int m_trayOverflowHover = -1;
    int m_lastClockMinute = -1;
    bool m_deferredHwInitDone = false;
    uint32_t m_lastTapFlashSeq = 0;
    ULONGLONG m_lastPopupCloseMs = 0;
    HHOOK m_popupMouseHook = nullptr;
    UINT m_msgTaskbarCreated = 0;
    bool m_fullscreenWinPinned = false;
    HHOOK m_fullscreenKeyHook = nullptr;
    HHOOK m_fullscreenDismissMouseHook = nullptr;
    static LRESULT CALLBACK PopupOutsideMouseHookProc(int nCode, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK FullscreenWinKeyHookProc(int nCode, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK FullscreenDismissMouseHookProc(int nCode, WPARAM wParam, LPARAM lParam);
    void UpdateFullscreenHooks();

    HWND m_duoPopupHwnd = nullptr;
    int m_duoPopupMode = 0; // 0=关闭, 1=亮度+音量控制浮层, 2=电池信息, 3=UIA 托盘自绘液态玻璃列表, 4=液态玻璃月历浮窗
    int m_duoPopupDragSlider = 0; // 0=无, 1=亮度滑块, 2=音量滑块
    int m_duoPopupW = 0;
    int m_duoPopupH = 0;
    int m_calYear = 0;
    int m_calMonth = 0;
    bool m_autoHideHidden = false;
    ULONGLONG m_autoHideLeaveMs = 0;
    void UpdateAutoHideState();
    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_popupSwapChain;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_popupD2d;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_popupTargetBmp;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_popupDcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> m_popupDcompVisual;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_popupTitleFormat;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_popupBodyFormat;

    void SwitchSystemInputMethod();
    void HandleDuoSlotClick(float localXDip);
    void RegisterAppBar();
    void UnregisterAppBar();
    bool IsAnyDuoFlyoutOpen() const;
    bool IsPointInDuoUnionRect(POINT pt) const;
    void ShowDuoQuickPopup(int mode);
    bool m_appBarRegistered = false;
    void HideDuoQuickPopup();
    void RenderDuoQuickPopup();
    void HandleDuoPopupSliderAt(int sliderId, float dipX);
    static LRESULT CALLBACK DuoPopupWndProc(HWND, UINT, WPARAM, LPARAM);

    // ===== 左岛自由拖拽排序 =====
    int m_dragItemIdx = -1;
    bool m_isDraggingBarItem = false;
    bool m_barDragCommitted = false;
    float m_dragDownX = 0.0f;
    float m_dragDownY = 0.0f;
    float m_dragCursorX = 0.0f;
    std::vector<float> m_itemOffsetX;
    void SaveTaskbarOrder();

    // ===== 左岛原生 DWM 实时画面缩略图预览浮窗 =====
    struct PreviewCard {
        HWND targetHwnd = nullptr;
        HTHUMBNAIL thumb = nullptr;
        std::wstring title;
        bool isFlashing = false;
        D2D1_RECT_F cardRect{};
        D2D1_RECT_F closeRect{};
        D2D1_RECT_F thumbRect{};
    };
    HWND m_previewHwnd = nullptr;
    HWND m_previewHitHwnd = nullptr;
    int m_previewBufW = 0;
    int m_previewBufH = 0;
    HWND m_previewOpenedFgHwnd = nullptr;
    ULONGLONG m_previewLeaveAt = 0;
    int m_previewAppIdx = -1;
    int m_pendingPreviewIdx = -1;
    int m_previewHoverCard = -1;
    int m_previewHoverClose = -1;
    bool m_previewTrackingLeave = false;
    int m_previewW = 0;
    int m_previewH = 0;
    std::vector<PreviewCard> m_previewCards;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_previewAppIcon;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_previewSwapChain;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_previewD2d;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_previewTargetBmp;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_previewDcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> m_previewDcompVisual;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_previewTitleFormat;

    void ShowPreviewForItem(int barItemIdx);
    void HidePreviewWindow();
    void DestroyPreviewResources();
    void UnregisterAllThumbnails();
    void RenderPreviewWindow();
    void ActivateSingleWindow(HWND target);
    static LRESULT CALLBACK PreviewWndProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK PreviewHitWndProc(HWND, UINT, WPARAM, LPARAM);

    // ===== 原生 DWM Aero Peek 全尺寸大窗实时预览 =====
    HWND m_peekHwnd = nullptr;
    HTHUMBNAIL m_peekThumb = nullptr;
    HWND m_peekTargetHwnd = nullptr;
    HWND m_pendingPeekTargetHwnd = nullptr;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_peekSwapChain;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_peekD2d;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_peekTargetBmp;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_peekDcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> m_peekDcompVisual;
    void ShowAeroPeek(HWND targetHwnd);
    void HideAeroPeek();
    static LRESULT CALLBACK PeekWndProc(HWND, UINT, WPARAM, LPARAM);
    bool InvokeTrayOverflowViaUia(bool& outOpenedNative);
    void EnumTrayItemsViaUia();
    void InvokeTrayItemByIndex(int index, UINT mouseMsg = WM_LBUTTONUP, POINT screenPt = {});
    void StartDuoAnimation(bool expand);
    void ShowNativeTrayOverflow();
    static constexpr UINT_PTR kTimerDuoAutoCollapse = 5206;
    static constexpr UINT kMsgBarSnapshotReady = WM_APP + 220;
    static constexpr UINT kMsgTrayOverflowReady = WM_APP + 221;
    std::shared_ptr<std::atomic<bool>> m_trayOverflowScanInFlight = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> m_asyncBarRefreshInFlight = std::make_shared<std::atomic<bool>>(false);
    int m_pwaRecheckCount = 0;
    static LRESULT CALLBACK DuoHitWndProc(HWND, UINT, WPARAM, LPARAM);
    bool m_trackingLeave = false;
    ULONGLONG m_duoLeaveAt = 0;
    bool m_duoAnimSettled = false;
    HWND m_duoHitHwnd = nullptr;
    void PollDuoClick();
    bool m_prevLButtonDown = false;
    void StepDuoAnimation();
    bool PointInDuoIsland(float xDip, float yDip) const;
    UINT m_realDpiRaw = 96;
    Microsoft::WRL::ComPtr<ID2D1StrokeStyle> m_roundStrokeStyle;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_duoImeFormat;
    void RefreshDpiScale();
    RECT m_pillScreenRect{};
    RECT m_glassScreenRect{};   // 玻璃层覆盖范围（整条系统任务栏）
    RECT m_monitorRect{};
    int m_bgW = 0;
    int m_bgH = 0;
    int m_shadowPadPx = 0;
    float m_pillRadiusDip = 22.0f;

    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_swapChain;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_swapChainRTV;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2dContext;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_targetBitmap;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_dcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> m_dcompVisual;

    // ===== LiquidGlass 2.0 双层背景 + 光学折射透镜引擎 =====
    LiquidGlassLensEffect m_lensEffect;
    BackdropCapture m_backdropCapture;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_baseBarTex;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_baseBarSRV;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_baseBarD2dBmp;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_blurredBackdropTex;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_blurredBackdropRTV;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_blurredBackdropD2dBmp;
    UINT m_lensTargetW = 0;
    UINT m_lensTargetH = 0;
    bool m_lensPassSkipHoverIcon = false;
};

} // namespace lg
