#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <wrl/client.h>
#include <functional>
#include <string>

#include "core/ConfigManager.h"

namespace lg {

class AppContext;

class WidgetBase {
public:
    struct HostCallbacks {
        std::function<void(int x, int y)> onPositionChanged;
        std::function<void(bool locked)> onLockedChanged;
        std::function<void()> onRequestHide;
    };

    WidgetBase(float widthDip, float heightDip, float cornerRadiusDip = 22.0f);
    virtual ~WidgetBase();

    WidgetBase(const WidgetBase&) = delete;
    WidgetBase& operator=(const WidgetBase&) = delete;

    bool Create(AppContext& ctx, const WidgetConfig& cfg, POINT defaultPosPx, HostCallbacks callbacks);
    virtual void Destroy();

    void RenderNow();
    void SetFullscreenHidden(bool hidden);
    void OnDesktopShown();
    void RefreshTheme(bool isLightTheme);
    void RefreshDisplayGeometry();
    void OnDeviceLost();
    void OnDeviceRestored();

    HWND OverlayHwnd() const { return m_overlayHwnd; }
    bool IsCreated() const { return m_overlayHwnd != nullptr; }
    void SetPositionPx(int x, int y);
    int PosX() const { return m_posX; }
    int PosY() const { return m_posY; }
    int WidthPx() const { return m_widthPx; }
    int HeightPx() const { return m_heightPx; }
    float DpiScale() const { return m_dpiScale; }

protected:
    virtual bool OnCreateContent() { return true; }
    virtual void OnDestroyContent() {}
    virtual void OnDrawContent(ID2D1DeviceContext* dc, float widthDip, float heightDip, bool isLightTheme) = 0;
    virtual bool OnPointerDown(float /*dipX*/, float /*dipY*/) { return false; }
    virtual void OnPointerMove(float /*dipX*/, float /*dipY*/) {}
    virtual void OnPointerLeave() {}
    virtual void OnPointerUp(float /*dipX*/, float /*dipY*/) {}
    virtual void OnWidgetTimer(UINT_PTR /*timerId*/) {}
    virtual bool OnCustomMessage(UINT /*msg*/, WPARAM /*wParam*/, LPARAM /*lParam*/, LRESULT& /*outResult*/) { return false; }
    virtual void OnFullscreenStateChanged(bool /*isFullscreen*/) {}
    virtual bool ShouldDrawGlassBackground() const { return true; }
    virtual void OnAppendContextMenu(HMENU /*hMenu*/) {}
    virtual bool OnContextMenuCommand(UINT /*cmd*/) { return false; }

    AppContext* Context() const { return m_ctx; }
    ID2D1DeviceContext* D2DContext() const { return m_d2dContext.Get(); }
    float WidthDip() const { return m_widthDip; }
    float HeightDip() const { return m_heightDip; }
    bool UseDarkInk() const { return m_useDarkInk; }

private:
    static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK BackdropWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    LRESULT HandleOverlayMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    bool CreateRenderResources();
    void ReleaseRenderResources();
    bool BindBackBuffer();
    void ApplyBackdropAcrylic(bool isLightTheme);
    void UpdateBackdropRoundRegion();
    void SyncBounds(bool elevateAboveDesktop);
    void SampleBackdropLuminance();
    void DrawGlassCapsule(ID2D1DeviceContext* dc);
    POINT ApplyMagneticSnap(int rawX, int rawY) const;
    void ShowContextMenu(POINT screenPt);

    AppContext* m_ctx = nullptr;
    HostCallbacks m_callbacks;

    HWND m_backdropHwnd = nullptr;
    HWND m_overlayHwnd = nullptr;

    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_swapChain;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2dContext;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_targetBitmap;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_dcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> m_dcompVisual;

    float m_widthDip = 240.0f;
    float m_heightDip = 110.0f;
    float m_cornerRadiusDip = 22.0f;
    float m_dpiScale = 1.0f;

    int m_posX = 0;
    int m_posY = 0;
    int m_widthPx = 240;
    int m_heightPx = 110;
    int m_lastRegionW = 0;
    int m_lastRegionH = 0;

    bool m_isLightTheme = false;
    bool m_useDarkInk = false;
    float m_backdropLuma = 0.5f;
    bool m_locked = false;
    bool m_fullscreenHidden = false;
    bool m_allowElevate = false;
    bool m_dragging = false;
    bool m_trackingMouse = false;
    POINT m_dragOffset{};
};

} // namespace lg
