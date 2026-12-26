#pragma once

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <cstdint>
#include <optional>
#include <string>

namespace lg {

struct GlassLensProfile {
    float bevelWidthPx = 15.0f;
    float refractStrengthPx = 22.0f;
    float centerZoom = 1.06f;
    float dispersionRatio = 0.16f;
    float protrudePx = 3.5f;
    float specularIntensity = 1.05f;
    float innerTroughDarkness = 0.14f;
    float stiffness = 360.0f;
    float damping = 24.0f;
};

struct LensTarget {
    float centerX = 0.0f;   // physical px in render target
    float centerY = 0.0f;   // physical px in render target
    float width = 44.0f;    // physical px (base icon pill width before protrude/stretch)
    float height = 44.0f;   // physical px (base capsule height before +2*protrudePx)
    float cornerRadius = 22.0f;
};

// Parameters for full-element WebGL-style Liquid Glass optical panel/capsule refraction
// (ported from martin65536/liquid-glass-webgl: SDF + circleMap refraction + 7-channel dispersion + dual-side specular).
struct GlassPanelParams {
    float centerX = 0.0f;           // physical px in render target
    float centerY = 0.0f;           // physical px in render target
    float halfW = 100.0f;           // physical px
    float halfH = 30.0f;            // physical px
    float cornerRadius = 24.0f;     // physical px
    float refractionHeight = 22.0f; // DIP (scaled by dpiScale inside shader)
    float refractionAmount = -28.0f;// DIP (negative bends rays inward like thick curved liquid glass)
    float depthEffect = 0.25f;      // radial depth bend
    float dispersion = 1.0f;        // 7-channel spectral chromatic dispersion at curved corners
    float saturation = 1.42f;       // vibrancy saturation boost (liquid-glass-webgl colorControls)
    float frostMix = 0.28f;         // interior blend toward Dual-Kawase blurred backdrop (0=pure crystal, 1=heavy frost)
    float specularIntensity = 0.88f;// dual-side directional specular rim highlight
    float tintR = 0.05f;
    float tintG = 0.09f;
    float tintB = 0.16f;
    float tintA = 0.14f;
    float dpiScale = 1.0f;
    float opacity = 1.0f;
    float highlightAngle = 0.785398f; // 45 deg diagonal light
    bool  additiveOverExisting = false;
};

// Reusable Liquid Glass 2.0 optical refraction + 240Hz spring physics engine.
// Shares the global ID3D11Device; owns zero extra devices and 0% idle CPU/GPU.
class LiquidGlassLensEffect {
public:
    LiquidGlassLensEffect() = default;
    ~LiquidGlassLensEffect() { Shutdown(); }

    LiquidGlassLensEffect(const LiquidGlassLensEffect&) = delete;
    LiquidGlassLensEffect& operator=(const LiquidGlassLensEffect&) = delete;

    bool Initialize(ID3D11Device* d3dDevice);
    void Shutdown();

    // Fixed 240Hz substep spring physics + volume-preserving velocity stretch.
    // Returns true while still animating; false once completely settled (idle 0% CPU/GPU).
    bool UpdatePhysics(float dt, std::optional<LensTarget> target);

    // Pass 1 helper: 3-level GPU Dual-Kawase blur (heavy frosted glass for StatusBar).
    void RunDualKawaseBlur(
        ID3D11DeviceContext* ctx,
        ID3D11ShaderResourceView* srcSRV,
        ID3D11RenderTargetView* dstRTV,
        UINT width,
        UINT height);

    // Light 1-level ~4px optical blur (exact match to admin_page_v13.py blur=4px crystal liquid glass for Dock & Launcher).
    void RunLightLiquidBlur(
        ID3D11DeviceContext* ctx,
        ID3D11ShaderResourceView* srcSRV,
        ID3D11RenderTargetView* dstRTV,
        UINT width,
        UINT height);

    // Pass 2: Optical refraction lens composited over BaseBarTex into outRTV.
    void Render(
        ID3D11DeviceContext* ctx,
        ID3D11ShaderResourceView* rawBackdropSRV,
        ID3D11ShaderResourceView* baseBarSRV,
        ID3D11RenderTargetView* outRTV);

    // Full-panel Liquid Glass optical shader (Dock capsule & Launcher panel):
    // SDF circleMap refraction + 7-channel spectral dispersion + vibrancy + dual-side specular rim + soft outer shadow.
    bool RenderGlassPanel(
        ID3D11DeviceContext* ctx,
        ID3D11ShaderResourceView* rawBackdropSRV,
        ID3D11ShaderResourceView* blurredBackdropSRV,
        ID3D11RenderTargetView* outRTV,
        UINT targetW,
        UINT targetH,
        const GlassPanelParams& params);

    // Checks shaders/liquid_glass_lens.hlsl and glass_profile.json timestamps and hot-reloads on change.
    bool TryHotReload(bool force = false);
    void SetAutoHotReloadEnabled(bool enabled) { m_autoHotReloadEnabled = enabled; }
    bool IsAutoHotReloadEnabled() const { return m_autoHotReloadEnabled; }

    void SetBaseCapsule(float cxPx, float cyPx, float halfWPx, float halfHPx, float radiusPx, float dpiScale);
    void SetTargetSize(UINT widthPx, UINT heightPx);

    GlassLensProfile& Profile() { return m_profile; }
    const GlassLensProfile& Profile() const { return m_profile; }
    bool LoadProfile();
    bool SaveProfile() const;

    bool IsActive() const { return m_alpha > 0.004f; }
    bool IsAnimating() const { return m_animating; }
    float CurrentAlpha() const { return m_alpha; }
    float CurrentCenterX() const { return m_curX; }
    float CurrentCenterY() const { return m_curY; }
    float LastGpuTimeMs() const { return m_lastGpuMs; }
    const std::wstring& ShaderPath() const { return m_shaderPath; }
    const std::wstring& ProfilePath() const { return m_profilePath; }

private:
    struct Spring1D {
        float value = 0.0f;
        float velocity = 0.0f;
        float target = 0.0f;
        void Snap(float v) { value = v; target = v; velocity = 0.0f; }
    };

    bool CompileShadersFromFile(const std::wstring& path);
    bool CompileShadersFromSource(const char* src, size_t len, const char* debugName);
    bool EnsureKawaseTargets(UINT width, UINT height);
    void ResolveAssetPaths();
    static bool GetFileWriteTime(const std::wstring& path, FILETIME& outFt);
    static void LogShaderEvent(const std::string& msg);

    ID3D11Device* m_device = nullptr; // borrowed global ID3D11Device

    Microsoft::WRL::ComPtr<ID3D11VertexShader> m_vs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_psKawaseDown;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_psKawaseUp;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_psLens;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_psPanel;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> m_linearClamp;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_kawaseCB;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_lensCB;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_panelCB;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> m_rsNoCull;
    Microsoft::WRL::ComPtr<ID3D11BlendState> m_bsOpaque;
    Microsoft::WRL::ComPtr<ID3D11BlendState> m_bsPremulAlpha;

    // 3-level Dual-Kawase pyramid textures (half, quarter, eighth)
    static constexpr int kKawaseLevels = 3;
    UINT m_kawaseBaseW = 0;
    UINT m_kawaseBaseH = 0;
    UINT m_kawaseW[kKawaseLevels]{};
    UINT m_kawaseH[kKawaseLevels]{};
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_kawaseTex[kKawaseLevels];
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_kawaseSRV[kKawaseLevels];
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_kawaseRTV[kKawaseLevels];

    // GPU timing queries (single-frame shader ms verification < 0.3ms)
    Microsoft::WRL::ComPtr<ID3D11Query> m_qDisjoint;
    Microsoft::WRL::ComPtr<ID3D11Query> m_qStart;
    Microsoft::WRL::ComPtr<ID3D11Query> m_qEnd;
    bool m_queryInFlight = false;
    float m_lastGpuMs = 0.0f;

    // 240Hz substep spring state
    GlassLensProfile m_profile{};
    Spring1D m_x{};
    Spring1D m_y{};
    Spring1D m_w{};
    Spring1D m_h{};
    Spring1D m_scale{};
    Spring1D m_alphaSpring{};
    float m_curX = 0.0f;
    float m_curY = 0.0f;
    float m_curW = 44.0f;
    float m_curH = 44.0f;
    float m_curRadius = 22.0f;
    float m_velX = 0.0f;
    float m_alpha = 0.0f;
    float m_accumDt = 0.0f;
    float m_timeSec = 0.0f;
    bool m_hasSnappedOnce = false;
    bool m_animating = false;

    // Base capsule geometry (physical px)
    float m_baseCx = 0.0f;
    float m_baseCy = 0.0f;
    float m_baseHalfW = 100.0f;
    float m_baseHalfH = 26.0f;
    float m_baseRadius = 26.0f;
    float m_dpiScale = 1.0f;
    UINT m_targetW = 1;
    UINT m_targetH = 1;

    // Hot-reload state
    std::wstring m_shaderPath;
    std::wstring m_profilePath;
    FILETIME m_lastShaderFt{};
    FILETIME m_lastProfileFt{};
    ULONGLONG m_lastHotCheckMs = 0;
    bool m_autoHotReloadEnabled = false;
};

} // namespace lg
