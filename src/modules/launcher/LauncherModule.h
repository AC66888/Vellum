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

#include "core/IModule.h"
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
    void OnDisplayChanged() override;
    void OnDeviceLost() override;
    void OnDeviceRestored() override;
    bool OnRenderFrame(float dt) override;

    void Toggle();
    void CloseAnimated();

private:
    static constexpr UINT kMsgIconReady = WM_APP + 210;
    static constexpr UINT_PTR kTimerPageDwell = 3001;
    static constexpr float kPanelW = 780.0f;
    static constexpr float kPanelH = 516.0f;
    static constexpr float kShadowPad = 24.0f;
    static constexpr float kCornerRadius = 24.0f;
    static constexpr int kGridCols = 6;
    static constexpr int kGridRows = 3;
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
        D2D1_RECT_F closeBtnRect{};
        float gridLeft = 0.0f;
        float gridTop = 0.0f;
        float cellW = 116.0f;
        float cellH = 126.0f;
        float iconSize = 52.0f;
        float dotsY = 0.0f;
    };

    static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    bool OpenPanel();
    void DestroyPanelNow();
    bool CreateRenderResources();
    void ReleaseRenderResources();
    bool BindBackBuffer();
    bool CreateTextFormats();
    void BakeStaticGlassBackground();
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
    void LaunchIndex(int index);
    int HitTestAppCell(float dipX, float dipY) const;
    int HitTestPageDot(float dipX, float dipY) const;
    void DrawLaunchpad(ID2D1DeviceContext* dc, float progress);

    AppContext* m_ctx = nullptr;
    AppIndex m_index;

    HWND m_overlayHwnd = nullptr;

    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_swapChain;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2dContext;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_targetBitmap;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_cachedGlassBg;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_dcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> m_dcompVisual;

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
    std::vector<IndexedApp> m_results;
    int m_selectedIndex = -1;
    int m_hoveredIndex = -1;
    bool m_closeHovered = false;
    int m_currentPage = 0;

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
    float m_mouseDipX = -1.0f;
    float m_mouseDipY = -1.0f;
};

} // namespace lg
