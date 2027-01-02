#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <wrl/client.h>
#include <string>
#include <vector>

#include "core/BackdropCapture.h"
#include "core/LiquidGlassLensEffect.h"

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
    bool isFlashing = false;
    float flashBreath = 0.0f;
    int windowCount = 0;
};

struct DockRenderState {
    D2D1_RECT_F capsuleRect{};
    float capsuleScreenLeftPx = 0.0f;
    float capsuleScreenTopPx = 0.0f;
    float capsuleRadius = 20.0f;
    float baseIconSize = 48.0f;
    float globalOpacity = 1.0f;
    bool isLightTheme = false;
    D2D1_COLOR_F themeSurfaceFill = D2D1::ColorF(0.06f, 0.08f, 0.12f, 0.24f);
    D2D1_COLOR_F themeAccent = D2D1::ColorF(0.32f, 0.66f, 1.0f, 0.96f);
    D2D1_COLOR_F themeTextPrimary = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f);
    D2D1_COLOR_F themeHighlightTop = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.62f);
    bool isDragHovering = false;
    bool vertical = false;              // 左右停靠：分隔线横向、倒影朝侧边
    int edge = 0;                       // 0=底 1=顶 2=左 3=右（倒影朝向）
    bool reflection = false;            // 图标倒影开关
    float reflectionRatio = 0.5f;       // 倒影可见比例 0-1
    std::vector<float> separatorXs;
    std::vector<DockRenderIcon> icons;

    // 悬停毛玻璃名称气泡
    std::wstring tooltipText;
    float tooltipAnchorX = 0.0f;
    float tooltipAnchorY = 0.0f;
    float tooltipAlpha = 0.0f;

    // 悬停会话列表
    struct PreviewCard {
        std::wstring title;
        int idx = 0;
    };
    std::vector<PreviewCard> previewCards;
    float previewAlpha = 0.0f;
    int previewHoverCard = -1;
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
    bool EnsureOpticalGlassTargets();
    void ReleaseOpticalGlassTargets();
    void DrawBuiltinIcon(const DockRenderIcon& icon, float alpha);
    void DrawIconReflection(const DockRenderState& state, const DockRenderIcon& icon, float half, float alpha);
    void DrawTooltip(const DockRenderState& state, float overlayDipW, float alpha);
    void DrawPreviewGallery(const DockRenderState& state, float alpha);

    GraphicsDevice* m_graphics = nullptr;
    HWND m_overlayHwnd = nullptr;
    UINT m_pixelWidth = 0;
    UINT m_pixelHeight = 0;
    float m_dpiScale = 1.0f;

    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_swapChain;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_swapChainRTV;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2dContext;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_targetBitmap;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_dcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> m_dcompVisual;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_tooltipFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_badgeFmt;

    // WebGL-grade GPU optical refraction + Dual-Kawase blur pipeline
    BackdropCapture m_backdropCapture;
    LiquidGlassLensEffect m_glassEffect;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_blurTex;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_blurSRV;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_blurRTV;
    UINT m_blurW = 0;
    UINT m_blurH = 0;
    ULONGLONG m_lastBackdropMs = 0;
    int m_lastBackdropScreenX = INT_MIN;
    int m_lastBackdropScreenY = INT_MIN;
};

} // namespace lg
