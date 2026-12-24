#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <wrl/client.h>

#include "core/IModule.h"
#include "modules/dock/SpringAnimator.h"
#include "modules/control_center/AudioController.h"
#include "modules/control_center/BrightnessController.h"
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
    void OnDeviceLost() override;
    void OnDeviceRestored() override;
    bool OnRenderFrame(float dt) override;

    void Toggle();
    void CloseAnimated();

private:
    static constexpr UINT kMsgAudioChanged = WM_APP + 301;
    static constexpr UINT kMsgBrightnessChanged = WM_APP + 302;
    static constexpr float kPanelW = 356.0f;
    static constexpr float kPanelH = 446.0f;
    static constexpr float kCornerRadius = 22.0f;

    static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK BackdropWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    bool OpenPanel();
    void DestroyPanelNow();
    bool CreateRenderResources();
    void ReleaseRenderResources();
    bool BindBackBuffer();
    bool CreateTextFormats();
    void ApplyBackdropAcrylic(bool isLightTheme);
    void SyncWindowBounds(float slideOffsetDip);

    void DrawPanel(ID2D1DeviceContext* dc, float alpha);
    void HandleSliderDrag(float dipX);
    void HandleClick(float dipX, float dipY);

    AppContext* m_ctx = nullptr;
    HWND m_backdropHwnd = nullptr;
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

    AudioController m_audio;
    BrightnessController m_brightness;
    WifiStatusInfo m_wifi;

    bool m_isOpen = false;
    bool m_closing = false;
    bool m_isLightTheme = false;
    float m_dpiScale = 1.0f;
    int m_baseX = 0;
    int m_baseY = 0;
    int m_widthPx = 340;
    int m_heightPx = 404;

    SpringValue m_openProgress{ 0.0f, 0.0f, 0.0f };
    int m_draggingSlider = 0; // 0=none, 1=volume, 2=brightness
    float m_mouseDipX = -1.0f;
    float m_mouseDipY = -1.0f;
    int m_deviceScroll = 0;
};

} // namespace lg
