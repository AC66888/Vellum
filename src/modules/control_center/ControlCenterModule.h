#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <wrl/client.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

#include "core/IModule.h"
#include "modules/dock/SpringAnimator.h"
#include "modules/control_center/NetworkHelper.h"

namespace lg {

class ControlCenterModule final : public IModule {
public:
    ControlCenterModule() = default;
    ~ControlCenterModule() override;

    std::wstring_view Name() const override { return L"ControlCenter"; }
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

private:
    static constexpr UINT kMsgAsyncStatusReady = WM_APP + 303;
    static constexpr float kPanelW = 368.0f;
    static constexpr float kPanelH = 520.0f;
    static constexpr float kCornerRadius = 22.0f;

    struct AsyncStatusData {
        std::atomic<bool> alive{ true };
        std::mutex mtx;
        WifiStatusInfo wifi;
        std::vector<WifiNetworkItem> wifiList;
        int powerMode = 1;
        HWND notifyHwnd = nullptr;
    };

    static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    bool OpenPanel();
    void DestroyPanelNow();
    bool CreateRenderResources();
    void ReleaseRenderResources();
    bool BindBackBuffer();
    bool CreateTextFormats();
    void SyncWindowBounds(float slideOffsetDip);
    void RefreshNetworkAndPowerAsync();

    void DrawPanel(ID2D1DeviceContext* dc, float alpha);
    void HandleSliderDrag(float dipX);
    void HandleClick(float dipX, float dipY);

    AppContext* m_ctx = nullptr;
    HWND m_overlayHwnd = nullptr;

    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_swapChain;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2dContext;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_targetBitmap;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_dcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> m_dcompVisual;

    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_titleFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_labelFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_subFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fluentFmt;

    WifiStatusInfo m_wifi;
    std::vector<WifiNetworkItem> m_wifiList;
    int m_powerMode = 1; // 0=节能, 1=平衡, 2=高性能
    int m_bottomTab = 0; // 0=音频输出, 1=应用混音, 2=Wi-Fi 列表
    std::shared_ptr<AsyncStatusData> m_asyncData;

    bool m_isOpen = false;
    bool m_closing = false;
    bool m_isLightTheme = false;
    float m_dpiScale = 1.0f;
    int m_baseX = 0;
    int m_baseY = 0;
    int m_widthPx = 368;
    int m_heightPx = 520;

    SpringValue m_openProgress{ 0.0f, 0.0f, 0.0f };
    int m_draggingSlider = 0; // 0=none, 1=主音量, 2=主亮度, 100+row=应用混音滑块
    DWORD m_draggingAppPid = 0;
    float m_mouseDipX = -1.0f;
    float m_mouseDipY = -1.0f;
    int m_listScroll = 0;
};

} // namespace lg
