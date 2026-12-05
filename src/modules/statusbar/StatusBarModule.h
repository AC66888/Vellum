#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <wrl/client.h>

#include "core/IModule.h"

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
    void OnDisplayChanged() override;
    void OnDeviceLost() override;
    void OnDeviceRestored() override;

    bool IsEnabled() const { return m_enabled; }
    void SetEnabled(bool enabled);

private:
    static constexpr UINT_PTR kTimerInitSync = 5201;

    static LRESULT CALLBACK GlassBgWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleGlassBgMessage(UINT msg, WPARAM wParam, LPARAM lParam);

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
    void SyncAndRenderGlass(HWND trayHwnd);

    AppContext* m_ctx = nullptr;
    bool m_enabled = false;
    bool m_isLightTheme = false;
    bool m_fullscreenHidden = false;
    bool m_tapAttached = false;
    DWORD m_tapExplorerPid = 0;
    HANDLE m_restoreEvent = nullptr;

    // 紧贴主任务栏正后方的纯穿透（WS_EX_LAYERED | WS_EX_TRANSPARENT）液态玻璃背景窗口
    HWND m_glassBgHwnd = nullptr;
    float m_dpiScale = 1.0f;
    RECT m_pillScreenRect{};
    RECT m_monitorRect{};
    int m_bgW = 0;
    int m_bgH = 0;
    int m_shadowPadPx = 0;
    float m_pillRadiusDip = 22.0f;

    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_swapChain;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2dContext;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_targetBitmap;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_dcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> m_dcompVisual;
};

} // namespace lg
