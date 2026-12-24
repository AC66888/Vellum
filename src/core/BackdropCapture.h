#pragma once

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

namespace lg {

// Full-GPU zero-readback local backdrop compositor for the bottom status bar.
// Base layer: 1:1 GPU wallpaper texture copy.
// Dynamic layer: When normal desktop windows overlap the bottom bar region,
// captures top intersecting window(s) via Windows.Graphics.Capture (CreateForWindow)
// directly into GPU RawBackdropTex — ZERO WDA_EXCLUDEFROMCAPTURE, ZERO recursive self-capture.
class BackdropCapture {
public:
    BackdropCapture();
    ~BackdropCapture();

    BackdropCapture(const BackdropCapture&) = delete;
    BackdropCapture& operator=(const BackdropCapture&) = delete;

    void Shutdown();

    // Ensures RawBackdropTex matches (widthPx, heightPx) and updates it on GPU.
    // Returns true if RawBackdropSRV() is valid.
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
    bool HasActiveWindowOverlap() const { return m_hasOverlap; }

private:
    struct WgcState;

    bool EnsureTarget(ID3D11Device* d3dDevice, UINT widthPx, UINT heightPx);
    void StopWgcSession();
    void TryCompositeOverlappingWindow(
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
    bool m_hasOverlap = false;
    ULONGLONG m_lastOverlapScanMs = 0;
    HWND m_overlapHwnd = nullptr;
    RECT m_overlapRect{};
    std::atomic<bool> m_shuttingDown{ false };
    std::atomic<bool> m_asyncTaskInFlight{ false };
    std::mutex m_wgcMutex;
    std::unique_ptr<WgcState> m_wgc;
};

} // namespace lg
