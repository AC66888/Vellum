#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <wrl/client.h>
#include <string>
#include <vector>

namespace lg {

class GraphicsDevice;

enum class DockBuiltinIcon {
    None = 0,
    Launchpad = 1,
    ControlCenter = 2,
    Settings = 3,
    RecycleBinEmpty = 4,
    RecycleBinFull = 5,
    Folder = 6
};

struct DockRenderIcon {
    ID2D1Bitmap1* bitmap = nullptr;
    DockBuiltinIcon builtin = DockBuiltinIcon::None;
    float centerX = 0.0f;
    float centerY = 0.0f;
    float drawSize = 48.0f;
    float opacity = 1.0f;
    bool isRunning = false;
    bool isHovered = false;
};

struct DockRenderState {
    D2D1_RECT_F capsuleRect{};
    float capsuleScreenLeftPx = 0.0f;
    float capsuleScreenTopPx = 0.0f;
    float capsuleRadius = 20.0f;
    float baseIconSize = 48.0f;
    float globalOpacity = 1.0f;
    bool isLightTheme = false;
    bool isDragHovering = false;
    std::vector<float> separatorXs;
    std::vector<DockRenderIcon> icons;

    // 悬停毛玻璃名称气泡
    std::wstring tooltipText;
    float tooltipAnchorX = 0.0f;
    float tooltipAnchorY = 0.0f;
    float tooltipAlpha = 0.0f;
};

class DockRenderer {
public:
    DockRenderer() = default;
    ~DockRenderer();

    DockRenderer(const DockRenderer&) = delete;
    DockRenderer& operator=(const DockRenderer&) = delete;

    bool Initialize(GraphicsDevice& graphics, HWND overlayHwnd, UINT pixelWidth, UINT pixelHeight, float dpiScale);
    void Shutdown();

    bool Resize(UINT pixelWidth, UINT pixelHeight, float dpiScale);
    HRESULT Render(const DockRenderState& state);

    ID2D1DeviceContext* DeviceContext() const { return m_d2dContext.Get(); }

private:
    bool BindBackBuffer();
    void DrawBuiltinIcon(const DockRenderIcon& icon, float alpha);
    void DrawTooltip(const DockRenderState& state, float overlayDipW, float alpha);

    GraphicsDevice* m_graphics = nullptr;
    HWND m_overlayHwnd = nullptr;
    UINT m_pixelWidth = 0;
    UINT m_pixelHeight = 0;
    float m_dpiScale = 1.0f;

    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_swapChain;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2dContext;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_targetBitmap;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_dcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> m_dcompVisual;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_tooltipFmt;
};

} // namespace lg
