#pragma once

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <dcomp.h>
#include <wincodec.h>
#include <wrl/client.h>

namespace lg {

class GraphicsDevice {
public:
    GraphicsDevice() = default;
    ~GraphicsDevice();

    GraphicsDevice(const GraphicsDevice&) = delete;
    GraphicsDevice& operator=(const GraphicsDevice&) = delete;

    bool Initialize();
    void Shutdown();
    bool Recreate();
    void TrimMemory() const;

    bool CreateSwapChainForComposition(
        UINT width,
        UINT height,
        Microsoft::WRL::ComPtr<IDXGISwapChain1>& outSwapChain) const;

    bool CreateSwapChainForHwnd(
        HWND hwnd,
        UINT width,
        UINT height,
        Microsoft::WRL::ComPtr<IDXGISwapChain1>& outSwapChain) const;

    bool CreateD2DDeviceContext(
        Microsoft::WRL::ComPtr<ID2D1DeviceContext>& outContext) const;

    ID3D11Device* D3DDevice() const { return m_d3dDevice.Get(); }
    ID2D1Factory1* D2DFactory() const { return m_d2dFactory.Get(); }
    IDWriteFactory* DWriteFactory() const { return m_dwriteFactory.Get(); }
    ID2D1Device* D2DDevice() const { return m_d2dDevice.Get(); }
    IDCompositionDesktopDevice* DCompDevice() const { return m_dcompDevice.Get(); }
    IWICImagingFactory* WICFactory() const { return m_wicFactory.Get(); }

    void RefreshBlurredWallpaper();
    ID2D1Bitmap1* BlurredWallpaper() const { return m_blurredWallpaper.Get(); }
    RECT WallpaperMonitorRect() const { return m_wallpaperMonRect; }

private:
    bool CreateDeviceResources();
    void ReleaseDeviceResources();

    Microsoft::WRL::ComPtr<ID2D1Factory1> m_d2dFactory;
    Microsoft::WRL::ComPtr<IDWriteFactory> m_dwriteFactory;
    Microsoft::WRL::ComPtr<IWICImagingFactory> m_wicFactory;

    Microsoft::WRL::ComPtr<ID3D11Device> m_d3dDevice;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_d3dContext;
    Microsoft::WRL::ComPtr<IDXGIDevice> m_dxgiDevice;
    Microsoft::WRL::ComPtr<IDXGIFactory2> m_dxgiFactory;
    Microsoft::WRL::ComPtr<ID2D1Device> m_d2dDevice;
    Microsoft::WRL::ComPtr<IDCompositionDesktopDevice> m_dcompDevice;

    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_blurredWallpaper;
    RECT m_wallpaperMonRect{};
};

} // namespace lg
