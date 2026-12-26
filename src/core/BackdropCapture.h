#pragma once

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

namespace lg {

// Full-GPU zero-readback local backdrop compositor for the bottom status bar.
// Base layer: 1:1 GPU wallpaper texture copy.
// Dynamic layer: Captures up to 2 side-by-side / overlapping normal desktop windows
// via Windows.Graphics.Capture (CreateForWindow) directly into GPU RawBackdropTex
// using shared lifetime state (zero raw-this detached UAF).
class BackdropCapture {
public:
    static constexpr size_t kMaxCapturedWindows = 2;

    BackdropCapture();
    ~BackdropCapture();

    BackdropCapture(const BackdropCapture&) = delete;
    BackdropCapture& operator=(const BackdropCapture&) = delete;

    void Shutdown();

    bool Update(
        ID3D11Device* d3dDevice,
        ID3D11DeviceContext* d3dCtx,
        ID3D11Texture2D* rawWallpaperTex,
        RECT monitorRect,
        RECT barScreenRect,
        UINT widthPx,
        UINT heightPx);

    ID3D11Texture2D* RawBackdropTexture() const { return m_rawTex.Get(); }
    ID3D11ShaderResourceView* RawBackdropSRV() const { return m_rawSRV.Get(); }
    ID3D11RenderTargetView* RawBackdropRTV() const { return m_rawRTV.Get(); }
    bool HasActiveWindowOverlap() const;

    struct WgcSlot;

private:
    struct SharedState;

    bool EnsureTarget(ID3D11Device* d3dDevice, UINT widthPx, UINT heightPx);
    void StopAllWgcSessions();
    void TryCompositeOverlappingWindows(
        ID3D11Device* d3dDevice,
        ID3D11DeviceContext* d3dCtx,
        RECT barScreenRect,
        UINT widthPx,
        UINT heightPx);

    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_rawTex;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_rawSRV;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_rawRTV;
    UINT m_width = 0;
    UINT m_height = 0;
    ULONGLONG m_lastOverlapScanMs = 0;
    std::shared_ptr<SharedState> m_shared;
};

} // namespace lg
