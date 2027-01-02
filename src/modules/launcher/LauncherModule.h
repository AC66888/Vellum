#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <wrl/client.h>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/BackdropCapture.h"
#include "core/IModule.h"
#include "core/LiquidGlassLensEffect.h"
#include "modules/dock/SpringAnimator.h"
#include "modules/launcher/AppIndex.h"

namespace lg {

class LauncherModule final : public IModule {
public:
    LauncherModule() = default;
    ~LauncherModule() override;

    std::wstring_view Name() const override { return L"AppLauncher"; }
    bool Init(AppContext& ctx) override;
    void Shutdown() override;

    void OnFullscreenChanged(bool isFullscreen) override;
    void OnThemeChanged(bool isLightTheme) override;
    void OnThemePresetChanged(const std::string& preset) override;
    void OnDisplayChanged() override;
    void OnDeviceLost() override;
    void OnDeviceRestored() override;
    bool OnRenderFrame(float dt) override;

    void Toggle();
    void CloseAnimated();
    bool IsOpen() const { return m_isOpen && !m_closing; }

private:
    static constexpr UINT kMsgIconReady = WM_APP + 210;
    static constexpr UINT kMsgOutsideClickClose = WM_APP + 211;
    static constexpr UINT_PTR kTimerPageDwell = 3001;
    static constexpr UINT_PTR kTimerDragEdgeFlip = 3002;
    static constexpr UINT_PTR kTimerCaretBlink = 3003;
    static constexpr float kPanelW = 680.0f;
    static constexpr float kPanelH = 548.0f;
    static constexpr float kShadowPad = 24.0f;
    static constexpr float kCornerRadius = 24.0f;
    static constexpr int kGridCols = 6;
    static constexpr int kGridRows = 2;
    static constexpr int kAppsPerPage = kGridCols * kGridRows;

    struct DecodedIcon {
        std::wstring path;
        UINT width = 0;
        UINT height = 0;
        std::vector<BYTE> bgra;
    };

    struct GridLayout {
        D2D1_RECT_F panelRect{};
        D2D1_RECT_F searchRect{};
        D2D1_RECT_F clearSearchRect{};
        D2D1_RECT_F closeBtnRect{};
        float gridLeft = 0.0f;
        float gridTop = 0.0f;
        float cellW = 116.0f;
        float cellH = 126.0f;
        float iconSize = 52.0f;
        float dotsY = 0.0f;
        D2D1_RECT_F toggleRects[6]{};
        D2D1_RECT_F themeSwatchRects[5]{};
        D2D1_RECT_F footerRect{};
        D2D1_RECT_F footerSettingsRect{};
        D2D1_RECT_F footerLockRect{};
        D2D1_RECT_F footerNativeStartRect{};
    };

    static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK OutsideMouseHookProc(int nCode, WPARAM wParam, LPARAM lParam);
    void InstallOutsideClickHook();
    void RemoveOutsideClickHook();
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    bool OpenPanel();
    void DestroyPanelNow();
    bool CreateRenderResources();
    void ReleaseRenderResources();
    bool BindBackBuffer();
    bool CreateTextFormats();
    void BakeStaticGlassBackground();
    bool UpdateLiveGlassBackground();
    void SyncWindowBounds();

    void StartIconWorkers();
    void StopIconWorkers();
    void PrioritizePageIcons(int page);
    void DrainReadyIcons();
    void IconWorkerLoop();

    GridLayout ComputeLayout() const;
    int PageCount() const;
    void GoToPage(int page);
    void UpdateSearchResults();
    void ClearSearchQuery();
    void PasteClipboardIntoQuery();
    void UpdateImeCompositionWindow();
    float MeasureTextWidthDip(const std::wstring& text) const;
    void ApplyCustomOrder();
    void CommitLauncherOrder();
    void ShowDragGhost(const std::wstring& launchPath, POINT screenPt);
    void MoveDragGhost(POINT screenPt);
    void DestroyDragGhost();
    void ShowAppContextMenu(int index, POINT screenPt);
    bool TryExecuteSpecialQuery();
    void LaunchIndex(int index);
    int HitTestAppCell(float dipX, float dipY) const;
    int HitTestAppCellHysteresis(float dipX, float dipY) const;
    int HitTestPageDot(float dipX, float dipY) const;
    int HitTestQuickControl(const GridLayout& l, float dipX, float dipY) const;
    void HandleQuickControlClick(int controlId);
    void DrawQuickControlsAndFooter(ID2D1DeviceContext* dc, const GridLayout& l, float alpha);
    D2D1_POINT_2F SlotCenterDip(const GridLayout& l, int idx, float pageOffset) const;
    void DrawLaunchpad(ID2D1DeviceContext* dc, float progress);

    AppContext* m_ctx = nullptr;
    AppIndex m_index;

    HWND m_overlayHwnd = nullptr;
    HHOOK m_outsideMouseHook = nullptr;

    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_swapChain;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2dContext;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_targetBitmap;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_cachedGlassBg;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_gpuBlurTex;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_gpuBlurSRV;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_gpuBlurRTV;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_gpuOutTex;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_gpuOutRTV;
    ULONGLONG m_lastBackdropRefreshMs = 0;
    bool m_glassInited = false;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_dcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> m_dcompVisual;
    BackdropCapture m_backdropCapture;
    LiquidGlassLensEffect m_glassEffect;

    // 预创建画刷（每帧零 COM 分配）
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_fgBrush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_subBrush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_hoverPillBrush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_closeBgBrush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_closeHoverBrush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_shadowTxtBrush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_placeholderBrush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_dotActiveBrush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_dotIdleBrush;

    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_inputFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_appNameFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_hintFmt;

    // 4 线程 STA 优先图标池缓存（关闭启动台立即全部释放）
    std::unordered_map<std::wstring, Microsoft::WRL::ComPtr<ID2D1Bitmap1>> m_lazyIcons;
    std::unordered_set<std::wstring> m_requestedIcons;

    std::mutex m_iconMtx;
    std::condition_variable m_iconCv;
    std::deque<std::wstring> m_iconQueue;
    std::vector<DecodedIcon> m_readyIcons;
    std::atomic<bool> m_stopWorkers{ false };
    std::atomic<bool> m_iconMsgPending{ false };
    std::vector<std::thread> m_iconWorkers;

    std::wstring m_query;
    std::wstring m_imeCompStr;
    std::wstring m_calcResult;
    std::wstring m_webSearchLabel;
    bool m_queryAllSelected = false;
    bool m_caretVisible = true;
    bool m_clearSearchHovered = false;
    std::vector<IndexedApp> m_results;
    int m_selectedIndex = -1;
    int m_hoveredIndex = -1;
    int m_hoveredQuickCtrl = -1;
    bool m_closeHovered = false;
    std::wstring m_userDisplayName;
    int m_currentPage = 0;

    // 拖动重排（逻辑槽位与视觉坐标解耦，支持 120Hz 顺移让位插值）
    int m_pressIndex = -1;
    float m_pressDipX = 0.0f;
    float m_pressDipY = 0.0f;
    bool m_dragActive = false;
    bool m_dragCommitted = false;
    bool m_draggingToDock = false;
    int m_dragEdgeZone = 0; // -1=左边缘翻页热区, 0=无, +1=右边缘翻页热区
    HWND m_dragGhostHwnd = nullptr;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_ghostSwapChain;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_ghostD2d;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_ghostTargetBmp;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_ghostDcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> m_ghostDcompVisual;
    bool m_orderDirtyOnSettle = false;
    int m_dragIndex = -1;
    int m_dropTarget = -1;
    float m_dragDipX = 0.0f;
    float m_dragDipY = 0.0f;
    std::unordered_map<std::wstring, D2D1_POINT_2F> m_iconVisualPos;

    bool m_isOpen = false;
    bool m_closing = false;
    bool m_dirty = true;
    bool m_isLightTheme = false;
    float m_dpiScale = 1.0f;
    int m_baseX = 0;
    int m_baseY = 0;
    int m_widthPx = 828;
    int m_heightPx = 564;

    SpringValue m_openProgress{ 0.0f, 0.0f, 0.0f };
    SpringValue m_pageOffset{ 0.0f, 0.0f, 0.0f };
    SpringValue m_pagePillX{ 0.0f, 0.0f, 0.0f };
    int m_hoveredPageDot = -1;
    int m_dwellPendingPage = -1;
    int m_lastHoverGlassIdx = -2;
    float m_mouseDipX = -1.0f;
    float m_mouseDipY = -1.0f;
};

} // namespace lg
