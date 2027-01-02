#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <wrl/client.h>
#include <functional>
#include <string>
#include <vector>

namespace lg {

class AppContext;

struct PreviewRequest {
    void* owner = nullptr;              // 发起方（StatusBarModule* 或 DockWindow*）
    std::wstring itemKey;               // 应用唯一标识（防抖去重）
    std::wstring appPath;               // 用于加载卡片标题栏小图标
    std::wstring fallbackTitle;
    std::vector<HWND> windows;          // 该应用的有效窗口列表
    int anchorCenterX = 0;              // 物理屏幕 X 中心
    int anchorTopY = 0;                 // 物理屏幕锚定顶边 Y（预览窗贴在其上方 10px）
    RECT triggerRect{};                 // 触发图标物理屏幕矩形（联合安全区）
    RECT monitorRect{};                 // 所在显示器物理矩形
    float dpiScale = 1.0f;
    bool isFlashing = false;
    std::function<void(HWND closedHwnd)> onWindowClosed;
    std::function<void(HWND targetHwnd)> onWindowActivated;
};

// 全局唯一窗口预览单例：Dock 栏与底部状态栏共享同一对常驻 RenderHwnd + HitHwnd，
// 零窗口重建、零 SwapChain 频繁 ResizeBuffers、带 120ms/60ms 悬停防抖与 Alpha=1 稳定点击命中。
class WindowPreviewPopup {
public:
    WindowPreviewPopup() = default;
    ~WindowPreviewPopup();

    WindowPreviewPopup(const WindowPreviewPopup&) = delete;
    WindowPreviewPopup& operator=(const WindowPreviewPopup&) = delete;

    void Initialize(AppContext& ctx);
    void Shutdown();

    // 优雅最小化（发送 WM_SYSCOMMAND/SC_MINIMIZE 完整保留 WPF_RESTORETOMAXIMIZED）
    static void MinimizeWindowReliably(HWND target);
    // 异步强制激活目标窗口（严格保留最大化/全屏态，仅在用户点击时收起开始菜单，0ms 阻塞 UI 线程）
    static void ForceActivateWindowAsync(HWND target, const std::wstring& fallbackExePath = {}, int launchShowCmd = SW_SHOWDEFAULT);
    // 显式开关：默认 false，仅用户主动开启时才给 cloudmusic.exe 附加 --remote-debugging-port=9222
    static void SetNcmCdpSyncEnabled(bool enabled);
    static bool IsNcmCdpSyncEnabled();
    void OnDeviceLost();
    void OnDeviceRestored();
    void OnDisplayChanged();

    // 带防抖请求弹出/切换预览（隐藏态 120ms，已显示切换不同应用 60ms）
    void RequestShow(PreviewRequest req);
    // 取消待弹出或延迟隐藏（移出图标 250ms 跨隙宽容）
    void RequestHideDelayed(void* owner, UINT delayMs = 250);
    void CancelPendingShow(void* owner);
    void HideImmediate();
    // 目标窗口最小化/关闭/销毁瞬间第一毫秒注销全部 DWM 缩略图并清屏隐藏 LivePeek
    void OnTargetWindowMinimizedOrDestroyed(HWND targetHwnd);

    bool IsVisible() const;
    bool HasPendingShow() const { return m_hasPendingReq; }
    void* CurrentOwner() const { return m_visible ? m_activeReq.owner : (m_hasPendingReq ? m_pendingReq.owner : nullptr); }
    HWND RenderHwnd() const { return m_renderHwnd; }
    HWND HitHwnd() const { return m_hitHwnd; }

private:
    struct CardLayout {
        HWND targetHwnd = nullptr;
        std::wstring title;
        HTHUMBNAIL thumb = nullptr;
        D2D1_RECT_F cardRect{};
        D2D1_RECT_F thumbRect{};
        D2D1_RECT_F closeRect{};
    };

    static constexpr UINT_PTR kTimerDebounceShow = 6101;
    static constexpr UINT_PTR kTimerDelayedHide = 6102;
    static constexpr UINT_PTR kTimerSafetyGuard = 6103;
    static constexpr UINT_PTR kTimerPeekShow = 6104;
    static constexpr UINT kShowDebounceMs = 175;
    static constexpr UINT kSwitchDebounceMs = 90;
    static constexpr UINT kPeekDelayMs = 180;

    static LRESULT CALLBACK RenderWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK HitWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK PeekWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleHitMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleTimerMessage(UINT_PTR timerId);

    bool EnsureWindowsAndResources(int needW, int needH, float dpiScale);
    void ReleaseRenderResources();
    void CommitShow(const PreviewRequest& req);
    void UnregisterThumbnails();
    void ShowLivePeek(HWND targetHwnd);
    void HideLivePeek();
    void Render();
    void ActivateWindowAsync(HWND target);

    AppContext* m_ctx = nullptr;
    HWND m_renderHwnd = nullptr;
    HWND m_hitHwnd = nullptr;
    HWND m_peekHwnd = nullptr;
    HTHUMBNAIL m_peekThumb = nullptr;
    HWND m_peekTargetHwnd = nullptr;
    HWND m_pendingPeekTargetHwnd = nullptr;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_peekSwapChain;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_peekD2d;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_peekTargetBmp;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_peekDcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> m_peekDcompVisual;

    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_swapChain;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2d;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_targetBmp;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_dcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> m_dcompVisual;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_titleFmt;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_appIcon;

    int m_bufW = 0; // SwapChain 只扩容不缩容
    int m_bufH = 0;
    int m_visW = 0; // 当前可见预览区物理尺寸
    int m_visH = 0;
    int m_peekMonW = 0;
    int m_peekMonH = 0;
    float m_dpiScale = 1.0f;
    bool m_visible = false;
    bool m_trackingLeave = false;
    bool m_suppressPeekUntilMove = false;
    int m_hoverCard = -1;
    int m_hoverClose = -1;
    HWND m_openedFgHwnd = nullptr;
    ULONGLONG m_openedAtMs = 0;
    ULONGLONG m_leaveStartMs = 0;

    bool m_hasPendingReq = false;
    PreviewRequest m_pendingReq{};
    PreviewRequest m_activeReq{};
    std::vector<CardLayout> m_cards;
};

} // namespace lg
