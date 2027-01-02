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
    ID3D11DeviceContext* D3DContext() const { return m_d3dContext.Get(); }
    ID2D1Factory1* D2DFactory() const { return m_d2dFactory.Get(); }
    IDWriteFactory* DWriteFactory() const { return m_dwriteFactory.Get(); }
    ID2D1Device* D2DDevice() const { return m_d2dDevice.Get(); }
    IDCompositionDesktopDevice* DCompDevice() const { return m_dcompDevice.Get(); }
    IWICImagingFactory* WICFactory() const { return m_wicFactory.Get(); }

    void RefreshBlurredWallpaper();
    // 允许动态/Shader 壁纸低频回灌当前帧纹理，使液态玻璃实时折射动态壁纸色彩
    void UpdateDynamicWallpaperFrame(ID3D11Texture2D* frameTex);
    ID2D1Bitmap1* BlurredWallpaper() const { return m_blurredWallpaper.Get(); }
    // 轻模糊、高分辨率的壁纸源：任务栏那条胶囊只有几十像素高，
    // 用全局那张 1280 宽的深度模糊图采样等于把纹理全抹平，需要单独一份。
    ID2D1Bitmap1* SharpWallpaper() const { return m_sharpWallpaper.Get(); }
    ID3D11Texture2D* RawWallpaperTexture() const { return m_rawWallpaperTex.Get(); }
    ID3D11ShaderResourceView* RawWallpaperSRV() const { return m_rawWallpaperSRV.Get(); }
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
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_sharpWallpaper;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_rawWallpaperTex;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_rawWallpaperSRV;
    RECT m_wallpaperMonRect{};
};

} // namespace lg
