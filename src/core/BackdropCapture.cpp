#include "core/BackdropCapture.h"

#include <dwmapi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <algorithm>
#include <chrono>
#include <thread>

namespace lg {

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgdx = winrt::Windows::Graphics::DirectX;
namespace wgd3d = winrt::Windows::Graphics::DirectX::Direct3D11;

struct BackdropCapture::WgcState {
    HWND capturedHwnd = nullptr;
    wgd3d::IDirect3DDevice winrtDevice{ nullptr };
    wgc::GraphicsCaptureItem item{ nullptr };
    wgc::Direct3D11CaptureFramePool framePool{ nullptr };
    wgc::GraphicsCaptureSession session{ nullptr };
    Microsoft::WRL::ComPtr<ID3D11Texture2D> lastFrameTex;
    UINT lastFrameW = 0;
    UINT lastFrameH = 0;
};

namespace {

struct OverlapQuery {
    RECT barRect{};
    DWORD selfPid = 0;
    HWND foundHwnd = nullptr;
    RECT foundRect{};
};

bool IsCapturableOverlapWindow(HWND hwnd, DWORD selfPid, const RECT& barRect, RECT& outRect) {
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
        return false;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == selfPid) {
        return false;
    }
    const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex & WS_EX_TOOLWINDOW) != 0) {
        return false;
    }
    BOOL cloaked = FALSE;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) {
        return false;
    }
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) > 0) {
        if (wcscmp(cls, L"Shell_TrayWnd") == 0 ||
            wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
            wcscmp(cls, L"Progman") == 0 ||
            wcscmp(cls, L"WorkerW") == 0) {
            return false;
        }
    }
    RECT wr{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &wr, sizeof(wr)))) {
        if (!GetWindowRect(hwnd, &wr)) {
            return false;
        }
    }
    RECT inter{};
    if (!IntersectRect(&inter, &wr, &barRect)) {
        return false;
    }
    if ((inter.right - inter.left) < 16 || (inter.bottom - inter.top) < 4) {
        return false;
    }
    outRect = wr;
    return true;
}

BOOL CALLBACK EnumOverlapProc(HWND hwnd, LPARAM lp) {
    auto* q = reinterpret_cast<OverlapQuery*>(lp);
    RECT wr{};
    if (IsCapturableOverlapWindow(hwnd, q->selfPid, q->barRect, wr)) {
        q->foundHwnd = hwnd;
        q->foundRect = wr;
        return FALSE; // Topmost intersecting normal window found (Z-order top -> bottom)
    }
    return TRUE;
}

} // namespace

BackdropCapture::BackdropCapture() = default;

BackdropCapture::~BackdropCapture() {
    Shutdown();
}

void BackdropCapture::StopWgcSession() {
    std::unique_ptr<WgcState> old;
    {
        std::lock_guard<std::mutex> lk(m_wgcMutex);
        old = std::move(m_wgc);
    }
    if (!old) {
        return;
    }
    try {
        if (old->session) {
            old->session.Close();
        }
        if (old->framePool) {
            old->framePool.Close();
        }
    } catch (...) {
    }
}

void BackdropCapture::Shutdown() {
    m_shuttingDown.store(true, std::memory_order_release);
    // 等待可能正在进行的后台 WGC 初始化收尾（最多 150ms），避免析构竞态
    for (int i = 0; i < 30 && m_asyncTaskInFlight.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    StopWgcSession();
    m_rawRTV.Reset();
    m_rawSRV.Reset();
    m_rawTex.Reset();
    m_width = 0;
    m_height = 0;
    m_overlapHwnd = nullptr;
    m_hasOverlap = false;
}

bool BackdropCapture::EnsureTarget(ID3D11Device* d3dDevice, UINT widthPx, UINT heightPx) {
    if (!d3dDevice || widthPx == 0 || heightPx == 0) {
        return false;
    }
    if (m_rawTex && m_width == widthPx && m_height == heightPx) {
        return true;
    }
    m_rawRTV.Reset();
    m_rawSRV.Reset();
    m_rawTex.Reset();
    m_width = widthPx;
    m_height = heightPx;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = widthPx;
    td.Height = heightPx;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    return SUCCEEDED(d3dDevice->CreateTexture2D(&td, nullptr, &m_rawTex)) &&
           SUCCEEDED(d3dDevice->CreateShaderResourceView(m_rawTex.Get(), nullptr, &m_rawSRV)) &&
           SUCCEEDED(d3dDevice->CreateRenderTargetView(m_rawTex.Get(), nullptr, &m_rawRTV));
}

void BackdropCapture::TryCompositeOverlappingWindow(
    ID3D11Device* d3dDevice,
    ID3D11DeviceContext* d3dCtx,
    RECT barScreenRect,
    UINT widthPx,
    UINT heightPx)
{
    if (m_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    // 彻底剥离 EnumWindows 与 WGC 会话创建/销毁到后台线程，UI 线程 0ms 阻塞
    const ULONGLONG now = GetTickCount64();
    if (now - m_lastOverlapScanMs >= 250 && !m_asyncTaskInFlight.exchange(true, std::memory_order_acq_rel)) {
        m_lastOverlapScanMs = now;
        Microsoft::WRL::ComPtr<ID3D11Device> devRef(d3dDevice);
        const DWORD selfPid = GetCurrentProcessId();
        std::thread([this, devRef, barScreenRect, selfPid]() {
            struct Guard {
                std::atomic<bool>& flag;
                ~Guard() { flag.store(false, std::memory_order_release); }
            } guard{ m_asyncTaskInFlight };

            if (m_shuttingDown.load(std::memory_order_acquire)) {
                return;
            }
            OverlapQuery q{};
            q.barRect = barScreenRect;
            q.selfPid = selfPid;
            EnumWindows(&EnumOverlapProc, reinterpret_cast<LPARAM>(&q));

            HWND curCaptured = nullptr;
            {
                std::lock_guard<std::mutex> lk(m_wgcMutex);
                m_overlapHwnd = q.foundHwnd;
                m_overlapRect = q.foundRect;
                m_hasOverlap = (q.foundHwnd != nullptr);
                if (m_wgc) {
                    curCaptured = m_wgc->capturedHwnd;
                }
            }

            if (!q.foundHwnd || !IsWindow(q.foundHwnd)) {
                if (curCaptured != nullptr) {
                    StopWgcSession();
                }
                return;
            }
            if (curCaptured == q.foundHwnd) {
                return;
            }

            // 在后台线程创建新的 WGC 会话，绝不阻塞 UI 主线程 157~203ms
            std::unique_ptr<WgcState> nextWgc;
            try {
                if (wgc::GraphicsCaptureSession::IsSupported() && devRef) {
                    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
                    winrt::com_ptr<::IInspectable> inspDev;
                    if (SUCCEEDED(devRef->QueryInterface(IID_PPV_ARGS(&dxgiDev))) && dxgiDev &&
                        SUCCEEDED(CreateDirect3D11DeviceFromDXGIDevice(dxgiDev.Get(), inspDev.put())) && inspDev) {
                        auto winrtDev = inspDev.as<wgd3d::IDirect3DDevice>();
                        auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
                        wgc::GraphicsCaptureItem item{ nullptr };
                        HRESULT hr = interop->CreateForWindow(
                            q.foundHwnd,
                            winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
                            winrt::put_abi(item));
                        if (SUCCEEDED(hr) && item) {
                            const auto sz = item.Size();
                            if (sz.Width > 0 && sz.Height > 0) {
                                auto pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
                                    winrtDev,
                                    wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                                    1,
                                    sz);
                                auto session = pool.CreateCaptureSession(item);
                                try {
                                    session.IsCursorCaptureEnabled(false);
                                    session.IsBorderRequired(false);
                                } catch (...) {
                                }
                                session.StartCapture();
                                nextWgc = std::make_unique<WgcState>();
                                nextWgc->capturedHwnd = q.foundHwnd;
                                nextWgc->winrtDevice = std::move(winrtDev);
                                nextWgc->item = std::move(item);
                                nextWgc->framePool = std::move(pool);
                                nextWgc->session = std::move(session);
                            }
                        }
                    }
                }
            } catch (...) {
                nextWgc.reset();
            }

            std::unique_ptr<WgcState> oldWgc;
            {
                std::lock_guard<std::mutex> lk(m_wgcMutex);
                oldWgc = std::move(m_wgc);
                if (!m_shuttingDown.load(std::memory_order_acquire)) {
                    m_wgc = std::move(nextWgc);
                } else {
                    if (nextWgc) {
                        try {
                            if (nextWgc->session) nextWgc->session.Close();
                            if (nextWgc->framePool) nextWgc->framePool.Close();
                        } catch (...) {}
                    }
                }
            }
            if (oldWgc) {
                try {
                    if (oldWgc->session) oldWgc->session.Close();
                    if (oldWgc->framePool) oldWgc->framePool.Close();
                } catch (...) {}
            }
        }).detach();
    }

    // UI 线程仅非阻塞 try_lock 读取已就绪的 WGC GPU 帧，绝不等待后台线程
    std::unique_lock<std::mutex> lk(m_wgcMutex, std::try_to_lock);
    if (!lk.owns_lock() || !m_wgc || !m_wgc->framePool) {
        return;
    }
    const RECT overlapRc = m_overlapRect;

    // Drain latest available GPU frame (zero CPU readback!)
    try {
        if (auto frame = m_wgc->framePool.TryGetNextFrame()) {
            auto surf = frame.Surface();
            auto access = surf.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            Microsoft::WRL::ComPtr<ID3D11Texture2D> frameTex;
            if (SUCCEEDED(access->GetInterface(IID_PPV_ARGS(&frameTex))) && frameTex) {
                D3D11_TEXTURE2D_DESC fd{};
                frameTex->GetDesc(&fd);
                if (!m_wgc->lastFrameTex || m_wgc->lastFrameW != fd.Width || m_wgc->lastFrameH != fd.Height) {
                    D3D11_TEXTURE2D_DESC copyDesc = fd;
                    copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    copyDesc.MiscFlags = 0;
                    m_wgc->lastFrameTex.Reset();
                    if (SUCCEEDED(d3dDevice->CreateTexture2D(&copyDesc, nullptr, &m_wgc->lastFrameTex))) {
                        m_wgc->lastFrameW = fd.Width;
                        m_wgc->lastFrameH = fd.Height;
                    }
                }
                if (m_wgc->lastFrameTex) {
                    d3dCtx->CopyResource(m_wgc->lastFrameTex.Get(), frameTex.Get());
                }
            }
            frame.Close();
        }
    } catch (...) {
    }

    // Composite the intersecting bottom strip from WGC GPU texture into RawBackdropTex
    if (m_wgc->lastFrameTex && m_wgc->lastFrameW > 0 && m_wgc->lastFrameH > 0) {
        RECT inter{};
        if (IntersectRect(&inter, &overlapRc, &barScreenRect)) {
            const LONG srcL = std::clamp<LONG>(inter.left - overlapRc.left, 0, static_cast<LONG>(m_wgc->lastFrameW));
            const LONG srcT = std::clamp<LONG>(inter.top - overlapRc.top, 0, static_cast<LONG>(m_wgc->lastFrameH));
            const LONG dstL = std::clamp<LONG>(inter.left - barScreenRect.left, 0, static_cast<LONG>(widthPx));
            const LONG dstT = std::clamp<LONG>(inter.top - barScreenRect.top, 0, static_cast<LONG>(heightPx));
            const LONG copyW = std::min<LONG>({
                inter.right - inter.left,
                static_cast<LONG>(m_wgc->lastFrameW) - srcL,
                static_cast<LONG>(widthPx) - dstL
            });
            const LONG copyH = std::min<LONG>({
                inter.bottom - inter.top,
                static_cast<LONG>(m_wgc->lastFrameH) - srcT,
                static_cast<LONG>(heightPx) - dstT
            });
            if (copyW > 0 && copyH > 0) {
                D3D11_BOX srcBox{};
                srcBox.left = static_cast<UINT>(srcL);
                srcBox.top = static_cast<UINT>(srcT);
                srcBox.front = 0;
                srcBox.right = static_cast<UINT>(srcL + copyW);
                srcBox.bottom = static_cast<UINT>(srcT + copyH);
                srcBox.back = 1;
                d3dCtx->CopySubresourceRegion(
                    m_rawTex.Get(), 0,
                    static_cast<UINT>(dstL), static_cast<UINT>(dstT), 0,
                    m_wgc->lastFrameTex.Get(), 0, &srcBox);
            }
        }
    }
}

bool BackdropCapture::Update(
    ID3D11Device* d3dDevice,
    ID3D11DeviceContext* d3dCtx,
    ID3D11Texture2D* rawWallpaperTex,
    RECT monitorRect,
    RECT barScreenRect,
    UINT widthPx,
    UINT heightPx)
{
    if (!d3dDevice || !d3dCtx || !EnsureTarget(d3dDevice, widthPx, heightPx)) {
        return false;
    }

    // 1. Copy 1:1 unblurred wallpaper sub-region directly on GPU
    const float clearCol[4] = { 0.08f, 0.10f, 0.14f, 1.0f };
    d3dCtx->ClearRenderTargetView(m_rawRTV.Get(), clearCol);

    if (rawWallpaperTex) {
        D3D11_TEXTURE2D_DESC wd{};
        rawWallpaperTex->GetDesc(&wd);
        const LONG srcL = std::clamp<LONG>(barScreenRect.left - monitorRect.left, 0, static_cast<LONG>(wd.Width));
        const LONG srcT = std::clamp<LONG>(barScreenRect.top - monitorRect.top, 0, static_cast<LONG>(wd.Height));
        const LONG copyW = std::min<LONG>(static_cast<LONG>(widthPx), static_cast<LONG>(wd.Width) - srcL);
        const LONG copyH = std::min<LONG>(static_cast<LONG>(heightPx), static_cast<LONG>(wd.Height) - srcT);
        if (copyW > 0 && copyH > 0) {
            D3D11_BOX box{};
            box.left = static_cast<UINT>(srcL);
            box.top = static_cast<UINT>(srcT);
            box.front = 0;
            box.right = static_cast<UINT>(srcL + copyW);
            box.bottom = static_cast<UINT>(srcT + copyH);
            box.back = 1;
            d3dCtx->CopySubresourceRegion(m_rawTex.Get(), 0, 0, 0, 0, rawWallpaperTex, 0, &box);
        }
    }

    // 2. If any normal window intersects the bottom status bar region, composite via WGC zero-readback
    TryCompositeOverlappingWindow(d3dDevice, d3dCtx, barScreenRect, widthPx, heightPx);
    return true;
}

} // namespace lg
