#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <wrl/client.h>
#include <functional>
#include <string>

#include "core/LiquidGlassLensEffect.h"

namespace lg {

class AppContext;

// Floating live shader & physics parameter tuner toggled via Ctrl + Shift + G.
class GlassTunerOverlay {
public:
    GlassTunerOverlay() = default;
    ~GlassTunerOverlay() { Close(); }

    GlassTunerOverlay(const GlassTunerOverlay&) = delete;
    GlassTunerOverlay& operator=(const GlassTunerOverlay&) = delete;

    void Bind(AppContext* ctx, LiquidGlassLensEffect* effect, std::function<void()> onChanged);
    void Toggle();
    void Close();
    void OnDisplayChanged();
    void OnDeviceLost();
    bool IsOpen() const { return m_open; }

private:
    static constexpr float kWinW = 344.0f;
    static constexpr float kWinH = 448.0f;
    static constexpr float kCorner = 18.0f;

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    bool Open();
    bool CreateResources();
    void ReleaseResources();
    void Render();
    void HandleSliderDrag(float dipX);
    void HandleClick(float dipX, float dipY);

    AppContext* m_ctx = nullptr;
    LiquidGlassLensEffect* m_effect = nullptr;
    std::function<void()> m_onChanged;

    HWND m_hwnd = nullptr;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_swapChain;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2d;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_targetBmp;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_dcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> m_dcompVisual;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_titleFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_labelFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_valFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_btnFmt;

    bool m_open = false;
    float m_dpiScale = 1.0f;
    int m_posX = 0;
    int m_posY = 0;
    int m_widthPx = 344;
    int m_heightPx = 448;
    bool m_draggingWin = false;
    POINT m_dragOff{};
    int m_draggingSlider = -1;
    float m_mouseX = -1.0f;
    float m_mouseY = -1.0f;
    std::wstring m_toast;
};

} // namespace lg
