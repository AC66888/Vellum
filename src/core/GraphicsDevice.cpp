#include "core/GraphicsDevice.h"
#include "core/ClickAuditLog.h"

#include <d3d10.h>
#include <d2d1effects.h>
#include <dxgi1_3.h>
#include <shlwapi.h>
#include <algorithm>
#include <cmath>
#include <string>

namespace lg {

using Microsoft::WRL::ComPtr;

GraphicsDevice::~GraphicsDevice() {
    Shutdown();
}

bool GraphicsDevice::Initialize() {
    if (!m_d2dFactory) {
        D2D1_FACTORY_OPTIONS options{};
        HRESULT hr = D2D1CreateFactory(
            D2D1_FACTORY_TYPE_SINGLE_THREADED,
            __uuidof(ID2D1Factory1),
            &options,
            reinterpret_cast<void**>(m_d2dFactory.GetAddressOf()));
        if (FAILED(hr)) {
            return false;
        }
    }

    if (!m_dwriteFactory) {
        HRESULT hr = DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED,
            __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(m_dwriteFactory.GetAddressOf()));
        if (FAILED(hr)) {
            return false;
        }
    }

    if (!m_wicFactory) {
        HRESULT hr = CoCreateInstance(
            CLSID_WICImagingFactory2,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&m_wicFactory));
        if (FAILED(hr)) {
            hr = CoCreateInstance(
                CLSID_WICImagingFactory,
                nullptr,
                CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(&m_wicFactory));
            if (FAILED(hr)) {
                return false;
            }
        }
    }

    return CreateDeviceResources();
}

bool GraphicsDevice::CreateDeviceResources() {
    ReleaseDeviceResources();

    UINT creationFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    constexpr D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0
    };

    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        creationFlags,
        featureLevels,
        ARRAYSIZE(featureLevels),
        D3D11_SDK_VERSION,
        &m_d3dDevice,
        nullptr,
        &m_d3dContext);

    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            creationFlags,
            featureLevels,
            ARRAYSIZE(featureLevels),
            D3D11_SDK_VERSION,
            &m_d3dDevice,
            nullptr,
            &m_d3dContext);
        if (FAILED(hr)) {
            return false;
        }
    }

    hr = m_d3dDevice.As(&m_dxgiDevice);
    if (FAILED(hr)) {
        return false;
    }

    // 全局启用 D3D11 多线程保护，确保 WGC Free-Threaded 与 Media Foundation 安全共享设备
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(m_d3dDevice.As(&mt)) && mt) {
        mt->SetMultithreadProtected(TRUE);
    }

    ComPtr<IDXGIAdapter> adapter;
    hr = m_dxgiDevice->GetAdapter(&adapter);
    if (FAILED(hr)) {
        return false;
    }

    hr = adapter->GetParent(IID_PPV_ARGS(&m_dxgiFactory));
    if (FAILED(hr)) {
        return false;
    }

    hr = m_d2dFactory->CreateDevice(m_dxgiDevice.Get(), &m_d2dDevice);
    if (FAILED(hr)) {
        return false;
    }

    hr = DCompositionCreateDevice2(
        m_d2dDevice.Get(),
        IID_PPV_ARGS(&m_dcompDevice));
    if (FAILED(hr)) {
        hr = DCompositionCreateDevice2(
            m_dxgiDevice.Get(),
            IID_PPV_ARGS(&m_dcompDevice));
        if (FAILED(hr)) {
            return false;
        }
    }

    RefreshBlurredWallpaper();
    return true;
}

void GraphicsDevice::ReleaseDeviceResources() {
    m_rawWallpaperSRV.Reset();
    m_rawWallpaperTex.Reset();
    m_sharpWallpaper.Reset();
    m_blurredWallpaper.Reset();
    m_dcompDevice.Reset();
    m_d2dDevice.Reset();
    m_dxgiFactory.Reset();
    m_dxgiDevice.Reset();
    m_d3dContext.Reset();
    m_d3dDevice.Reset();
}

void GraphicsDevice::Shutdown() {
    ReleaseDeviceResources();
    m_wicFactory.Reset();
    m_dwriteFactory.Reset();
    m_d2dFactory.Reset();
}

bool GraphicsDevice::Recreate() {
    return CreateDeviceResources();
}

void GraphicsDevice::TrimMemory() const {
    if (!m_dxgiDevice) {
        return;
    }
    ComPtr<IDXGIDevice3> dxgiDevice3;
    if (SUCCEEDED(m_dxgiDevice.As(&dxgiDevice3)) && dxgiDevice3) {
        dxgiDevice3->Trim();
    }
}

bool GraphicsDevice::CreateSwapChainForComposition(
    UINT width,
    UINT height,
    ComPtr<IDXGISwapChain1>& outSwapChain) const {
    if (!m_dxgiFactory || !m_d3dDevice || width == 0 || height == 0) {
        return false;
    }

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.Stereo = FALSE;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

    HRESULT hr = m_dxgiFactory->CreateSwapChainForComposition(
        m_d3dDevice.Get(),
        &desc,
        nullptr,
        &outSwapChain);
    return SUCCEEDED(hr);
}

bool GraphicsDevice::CreateSwapChainForHwnd(
    HWND hwnd,
    UINT width,
    UINT height,
    ComPtr<IDXGISwapChain1>& outSwapChain) const {
    if (!m_dxgiFactory || !m_d3dDevice || !hwnd || width == 0 || height == 0) {
        return false;
    }

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.Stereo = FALSE;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

    HRESULT hr = m_dxgiFactory->CreateSwapChainForHwnd(
        m_d3dDevice.Get(),
        hwnd,
        &desc,
        nullptr,
        nullptr,
        &outSwapChain);
    return SUCCEEDED(hr);
}

bool GraphicsDevice::CreateD2DDeviceContext(ComPtr<ID2D1DeviceContext>& outContext) const {
    if (!m_d2dDevice) {
        return false;
    }
    HRESULT hr = m_d2dDevice->CreateDeviceContext(
        D2D1_DEVICE_CONTEXT_OPTIONS_NONE,
        &outContext);
    return SUCCEEDED(hr);
}

void GraphicsDevice::RefreshBlurredWallpaper() {
    m_rawWallpaperSRV.Reset();
    m_rawWallpaperTex.Reset();
    m_sharpWallpaper.Reset();
    m_blurredWallpaper.Reset();
    if (!m_d2dDevice || !m_wicFactory) {
        return;
    }

    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hMon, &mi)) {
        return;
    }
    m_wallpaperMonRect = mi.rcMonitor;
    const float monW = static_cast<float>(std::max(1L, m_wallpaperMonRect.right - m_wallpaperMonRect.left));
    const float monH = static_cast<float>(std::max(1L, m_wallpaperMonRect.bottom - m_wallpaperMonRect.top));

    std::wstring wpPath;
    wchar_t sysWp[MAX_PATH]{};
    if (SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, sysWp, 0) && sysWp[0] != L'\0' && PathFileExistsW(sysWp)) {
        wpPath = sysWp;
    } else {
        wchar_t transcoded[MAX_PATH]{};
        if (ExpandEnvironmentStringsW(L"%APPDATA%\\Microsoft\\Windows\\Themes\\TranscodedWallpaper", transcoded, MAX_PATH) > 0 &&
            PathFileExistsW(transcoded)) {
            wpPath = transcoded;
        }
    }
    if (wpPath.empty()) {
        return;
    }

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(m_wicFactory->CreateDecoderFromFilename(
            wpPath.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder))) {
        return;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) {
        return;
    }
    UINT srcW = 0, srcH = 0;
    if (FAILED(frame->GetSize(&srcW, &srcH)) || srcW == 0 || srcH == 0) {
        return;
    }

    // 缩放到 1280px 宽的轻量级离屏纹理，低半径轻柔模糊（sigma=4.2）呈现苹果级高通透清澈液态玻璃，绝不发灰发雾
    const UINT dstW = 1280u;
    const UINT dstH = std::max(1u, static_cast<UINT>(std::lround(static_cast<double>(dstW) * monH / monW)));

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(m_wicFactory->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return;
    }

    // 按主屏纵横比居中裁切（Fill 模式），保证屏内采样坐标 1:1 对齐真实桌面壁纸
    const double srcAspect = static_cast<double>(srcW) / static_cast<double>(srcH);
    const double monAspect = static_cast<double>(monW) / static_cast<double>(monH);
    WICRect crop{ 0, 0, static_cast<INT>(srcW), static_cast<INT>(srcH) };
    if (srcAspect > monAspect) {
        INT newW = static_cast<INT>(std::lround(srcH * monAspect));
        crop.X = std::max(0, (static_cast<INT>(srcW) - newW) / 2);
        crop.Width = std::clamp(newW, 1, static_cast<INT>(srcW) - crop.X);
    } else if (srcAspect < monAspect) {
        INT newH = static_cast<INT>(std::lround(srcW / monAspect));
        crop.Y = std::max(0, (static_cast<INT>(srcH) - newH) / 2);
        crop.Height = std::clamp(newH, 1, static_cast<INT>(srcH) - crop.Y);
    }

    ComPtr<IWICBitmapClipper> clipper;
    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(m_wicFactory->CreateBitmapClipper(&clipper)) ||
        FAILED(clipper->Initialize(conv.Get(), &crop)) ||
        FAILED(m_wicFactory->CreateBitmapScaler(&scaler)) ||
        FAILED(scaler->Initialize(clipper.Get(), dstW, dstH, WICBitmapInterpolationModeFant))) {
        return;
    }

    ComPtr<ID2D1DeviceContext> dc;
    if (!CreateD2DDeviceContext(dc)) {
        return;
    }

    D2D1_BITMAP_PROPERTIES1 srcProps = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    ComPtr<ID2D1Bitmap1> rawBmp;
    if (FAILED(dc->CreateBitmapFromWicBitmap(scaler.Get(), &srcProps, &rawBmp))) {
        return;
    }

    D2D1_BITMAP_PROPERTIES1 targetProps = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    ComPtr<ID2D1Bitmap1> blurred;
    if (FAILED(dc->CreateBitmap(D2D1::SizeU(dstW, dstH), nullptr, 0, &targetProps, &blurred))) {
        return;
    }

    ComPtr<ID2D1Effect> blurEffect;
    ComPtr<ID2D1Effect> satEffect;
    if (FAILED(dc->CreateEffect(CLSID_D2D1GaussianBlur, &blurEffect)) ||
        FAILED(dc->CreateEffect(CLSID_D2D1Saturation, &satEffect))) {
        m_blurredWallpaper = rawBmp;
        return;
    }

    blurEffect->SetInput(0, rawBmp.Get());
    blurEffect->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, 3.6f);
    blurEffect->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
    blurEffect->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, D2D1_GAUSSIANBLUR_OPTIMIZATION_BALANCED);

    satEffect->SetInputEffect(0, blurEffect.Get());
    satEffect->SetValue(D2D1_SATURATION_PROP_SATURATION, 1.45f);

    dc->SetTarget(blurred.Get());
    dc->BeginDraw();
    dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f));
    dc->DrawImage(satEffect.Get());
    const bool blurDrew = SUCCEEDED(dc->EndDraw());
    dc->SetTarget(nullptr);

    // 关键：带 D2D1_BITMAP_OPTIONS_TARGET 的位图只能当渲染目标，不能作为 DrawBitmap 的源，
    // 直接拿它去画会因为非法调用而静默失败——玻璃只剩白色叠加层，也就是那一块白。
    // 所以复制成一张普通位图，之后所有玻璃采样都用这张。
    if (blurDrew) {
        D2D1_BITMAP_PROPERTIES1 sampleProps = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        ComPtr<ID2D1Bitmap1> sampled;
        if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(dstW, dstH), nullptr, 0, &sampleProps, &sampled)) &&
            SUCCEEDED(sampled->CopyFromBitmap(nullptr, blurred.Get(), nullptr))) {
            m_blurredWallpaper = sampled;
        } else {
            m_blurredWallpaper = rawBmp;
        }
    }

    // 轻模糊高分辨率版：任务栏胶囊只有几十像素高，用上面那张 1280 宽的
    // 深度模糊图去采样，纹理会被彻底抹平（看起来就是一整块纯色玻璃）。
    // 这里按 1:1 屏幕分辨率再生成一份，模糊只用来压掉噪点。
    {
        const UINT sharpW = static_cast<UINT>(std::max(1.0f, monW));
        const UINT sharpH = static_cast<UINT>(std::max(1.0f, monH));
        ComPtr<IWICBitmapScaler> sharpScaler;
        ComPtr<ID2D1Bitmap1> sharpRaw;
        if (SUCCEEDED(m_wicFactory->CreateBitmapScaler(&sharpScaler)) &&
            SUCCEEDED(sharpScaler->Initialize(clipper.Get(), sharpW, sharpH,
                                              WICBitmapInterpolationModeFant)) &&
            SUCCEEDED(dc->CreateBitmapFromWicBitmap(sharpScaler.Get(), &srcProps, &sharpRaw))) {
            // 同步生成 1:1 未模糊 D3D11 GPU 壁纸纹理，供 LiquidGlassLensEffect 零回读折射采样
            m_rawWallpaperSRV.Reset();
            m_rawWallpaperTex.Reset();
            if (m_d3dDevice) {
                D3D11_TEXTURE2D_DESC rtd{};
                rtd.Width = sharpW;
                rtd.Height = sharpH;
                rtd.MipLevels = 1;
                rtd.ArraySize = 1;
                rtd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                rtd.SampleDesc.Count = 1;
                rtd.Usage = D3D11_USAGE_DEFAULT;
                rtd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
                ComPtr<ID3D11Texture2D> rawTex;
                ComPtr<IDXGISurface> rawSurf;
                ComPtr<ID2D1Bitmap1> rawTarget;
                if (SUCCEEDED(m_d3dDevice->CreateTexture2D(&rtd, nullptr, &rawTex)) &&
                    SUCCEEDED(rawTex.As(&rawSurf)) &&
                    SUCCEEDED(dc->CreateBitmapFromDxgiSurface(rawSurf.Get(), &targetProps, &rawTarget))) {
                    dc->SetTarget(rawTarget.Get());
                    dc->BeginDraw();
                    dc->DrawBitmap(sharpRaw.Get());
                    if (SUCCEEDED(dc->EndDraw())) {
                        ComPtr<ID3D11ShaderResourceView> rawSrv;
                        if (SUCCEEDED(m_d3dDevice->CreateShaderResourceView(rawTex.Get(), nullptr, &rawSrv))) {
                            m_rawWallpaperTex = std::move(rawTex);
                            m_rawWallpaperSRV = std::move(rawSrv);
                        }
                    }
                    dc->SetTarget(nullptr);
                }
            }
            ComPtr<ID2D1Bitmap1> sharpTargetBmp;
            if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(sharpW, sharpH), nullptr, 0,
                                           &targetProps, &sharpTargetBmp))) {
                ComPtr<ID2D1Effect> lightBlur;
                if (SUCCEEDED(dc->CreateEffect(CLSID_D2D1GaussianBlur, &lightBlur))) {
                    lightBlur->SetInput(0, sharpRaw.Get());
                    lightBlur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, 0.8f);
                    lightBlur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
                    dc->SetTarget(sharpTargetBmp.Get());
                    dc->BeginDraw();
                    dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f));
                    dc->DrawImage(lightBlur.Get());
                    if (SUCCEEDED(dc->EndDraw())) {
                        D2D1_BITMAP_PROPERTIES1 sp = D2D1::BitmapProperties1(
                            D2D1_BITMAP_OPTIONS_NONE,
                            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                        ComPtr<ID2D1Bitmap1> sharpSample;
                        if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(sharpW, sharpH), nullptr, 0,
                                                       &sp, &sharpSample)) &&
                            SUCCEEDED(sharpSample->CopyFromBitmap(nullptr, sharpTargetBmp.Get(), nullptr))) {
                            m_sharpWallpaper = sharpSample;
                        }
                    }
                    dc->SetTarget(nullptr);
                }
            }
        }
    }
    // 仅在 --debug-audit 开启时记录壁纸诊断，Release 默认零临时文件写入
    if (ClickAuditLog::Instance().IsEnabled()) {
        ClickAuditLog::Instance().Log(
            "WALLPAPER", "src=%ux%u dst=%ux%u bitmap=%s",
            srcW, srcH, dstW, dstH, m_blurredWallpaper ? "OK" : "NULL");
    }
}

void GraphicsDevice::UpdateDynamicWallpaperFrame(ID3D11Texture2D* frameTex) {
    if (!frameTex || !m_d3dDevice || !m_d3dContext || !m_d2dDevice) {
        return;
    }
    D3D11_TEXTURE2D_DESC fd{};
    frameTex->GetDesc(&fd);
    if (fd.Width == 0 || fd.Height == 0) {
        return;
    }

    // 1. 更新 1:1 RawWallpaperTex 供 HLSL 折射采样
    bool needCreate = !m_rawWallpaperTex;
    if (m_rawWallpaperTex) {
        D3D11_TEXTURE2D_DESC rd{};
        m_rawWallpaperTex->GetDesc(&rd);
        if (rd.Width != fd.Width || rd.Height != fd.Height || rd.Format != fd.Format) {
            needCreate = true;
        }
    }
    if (needCreate) {
        m_rawWallpaperSRV.Reset();
        m_rawWallpaperTex.Reset();
        D3D11_TEXTURE2D_DESC rtd{};
        rtd.Width = fd.Width;
        rtd.Height = fd.Height;
        rtd.MipLevels = 1;
        rtd.ArraySize = 1;
        rtd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        rtd.SampleDesc.Count = 1;
        rtd.Usage = D3D11_USAGE_DEFAULT;
        rtd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (SUCCEEDED(m_d3dDevice->CreateTexture2D(&rtd, nullptr, &m_rawWallpaperTex))) {
            m_d3dDevice->CreateShaderResourceView(m_rawWallpaperTex.Get(), nullptr, &m_rawWallpaperSRV);
        }
    }
    if (m_rawWallpaperTex) {
        m_d3dContext->CopyResource(m_rawWallpaperTex.Get(), frameTex);
    }

    // 2. 低成本生成缩略模糊位图供 Widgets/面板玻璃采样
    ComPtr<ID2D1DeviceContext> dc;
    if (!m_rawWallpaperTex || !CreateD2DDeviceContext(dc)) {
        return;
    }
    ComPtr<IDXGISurface> srcSurf;
    if (FAILED(m_rawWallpaperTex.As(&srcSurf))) {
        return;
    }
    D2D1_BITMAP_PROPERTIES1 srcProps = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    ComPtr<ID2D1Bitmap1> srcBmp;
    if (FAILED(dc->CreateBitmapFromDxgiSurface(srcSurf.Get(), &srcProps, &srcBmp))) {
        return;
    }

    const UINT dstW = 640u;
    const UINT dstH = std::max(1u, static_cast<UINT>(std::lround(static_cast<double>(dstW) * fd.Height / fd.Width)));
    D2D1_BITMAP_PROPERTIES1 targetProps = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    ComPtr<ID2D1Bitmap1> scaledTarget;
    if (FAILED(dc->CreateBitmap(D2D1::SizeU(dstW, dstH), nullptr, 0, &targetProps, &scaledTarget))) {
        return;
    }
    dc->SetTarget(scaledTarget.Get());
    dc->BeginDraw();
    dc->DrawBitmap(srcBmp.Get(), D2D1::RectF(0.0f, 0.0f, static_cast<float>(dstW), static_cast<float>(dstH)),
                   1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
    if (SUCCEEDED(dc->EndDraw())) {
        dc->SetTarget(nullptr);
        D2D1_BITMAP_PROPERTIES1 sampleProps = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        ComPtr<ID2D1Bitmap1> sampled;
        if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(dstW, dstH), nullptr, 0, &sampleProps, &sampled)) &&
            SUCCEEDED(sampled->CopyFromBitmap(nullptr, scaledTarget.Get(), nullptr))) {
            m_blurredWallpaper = sampled;
        }
    } else {
        dc->SetTarget(nullptr);
    }
}

} // namespace lg
