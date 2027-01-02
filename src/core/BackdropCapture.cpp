#include "core/BackdropCapture.h"
#include "core/WorkerPool.h"

#include <dwmapi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <algorithm>
#include <vector>

namespace lg {

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgdx = winrt::Windows::Graphics::DirectX;
namespace wgd3d = winrt::Windows::Graphics::DirectX::Direct3D11;

struct BackdropCapture::WgcSlot {
    HWND capturedHwnd = nullptr;
    RECT windowRect{};
    winrt::Windows::Graphics::SizeInt32 poolSize{};
    wgd3d::IDirect3DDevice winrtDevice{ nullptr };
    wgc::GraphicsCaptureItem item{ nullptr };
    wgc::Direct3D11CaptureFramePool framePool{ nullptr };
    wgc::GraphicsCaptureSession session{ nullptr };
    Microsoft::WRL::ComPtr<ID3D11Texture2D> lastFrameTex;
    UINT lastFrameW = 0;
    UINT lastFrameH = 0;

    void Close() noexcept {
        try {
            if (session) {
                session.Close();
            }
            if (framePool) {
                framePool.Close();
            }
        } catch (...) {
        }
        session = nullptr;
        framePool = nullptr;
        item = nullptr;
        winrtDevice = nullptr;
        lastFrameTex.Reset();
        capturedHwnd = nullptr;
        lastFrameW = 0;
        lastFrameH = 0;
    }
};

struct BackdropCapture::SharedState {
    std::atomic<bool> shuttingDown{ false };
    std::atomic<bool> asyncTaskInFlight{ false };
    std::atomic<bool> hasOverlap{ false };
    std::mutex wgcMutex;
    std::vector<std::unique_ptr<WgcSlot>> slots; // Z-order top -> bottom (max kMaxCapturedWindows)
};

namespace {

struct OverlapHit {
    HWND hwnd = nullptr;
    RECT winRect{};
    RECT interRect{};
};

struct OverlapQuery {
    RECT barRect{};
    DWORD selfPid = 0;
    std::vector<OverlapHit> hits;
};

bool RectContainsHorizontally(const RECT& outer, const RECT& inner) {
    return outer.left <= inner.left + 8 && outer.right >= inner.right - 8;
}

bool IsCapturableOverlapWindow(HWND hwnd, DWORD selfPid, const RECT& barRect, RECT& outRect, RECT& outInter) {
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
    outInter = inter;
    return true;
}

BOOL CALLBACK EnumOverlapProc(HWND hwnd, LPARAM lp) {
    auto* q = reinterpret_cast<OverlapQuery*>(lp);
    RECT wr{};
    RECT inter{};
    if (!IsCapturableOverlapWindow(hwnd, q->selfPid, q->barRect, wr, inter)) {
        return TRUE;
    }

    // 若已经被更高 Z 序窗口完全横向覆盖，则跳过
    for (const auto& existing : q->hits) {
        if (RectContainsHorizontally(existing.interRect, inter)) {
            return TRUE;
        }
    }

    q->hits.push_back(OverlapHit{ hwnd, wr, inter });

    // 若已完全覆盖整个底栏宽或已达到上限，提前结束枚举
    if (q->hits.size() >= BackdropCapture::kMaxCapturedWindows ||
        RectContainsHorizontally(inter, q->barRect)) {
        return FALSE;
    }
    return TRUE;
}

std::unique_ptr<BackdropCapture::WgcSlot> CreateSlotForWindow(
    ID3D11Device* d3dDevice,
    HWND targetHwnd,
    const RECT& winRect) {
    if (!d3dDevice || !targetHwnd || !IsWindow(targetHwnd)) {
        return nullptr;
    }
    try {
        if (!wgc::GraphicsCaptureSession::IsSupported()) {
            return nullptr;
        }
        Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
        winrt::com_ptr<::IInspectable> inspDev;
        if (FAILED(d3dDevice->QueryInterface(IID_PPV_ARGS(&dxgiDev))) || !dxgiDev ||
            FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgiDev.Get(), inspDev.put())) || !inspDev) {
            return nullptr;
        }
        auto winrtDev = inspDev.as<wgd3d::IDirect3DDevice>();
        auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        wgc::GraphicsCaptureItem item{ nullptr };
        HRESULT hr = interop->CreateForWindow(
            targetHwnd,
            winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
            winrt::put_abi(item));
        if (FAILED(hr) || !item) {
            return nullptr;
        }
        const auto sz = item.Size();
        if (sz.Width <= 0 || sz.Height <= 0) {
            return nullptr;
        }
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

        auto slot = std::make_unique<BackdropCapture::WgcSlot>();
        slot->capturedHwnd = targetHwnd;
        slot->windowRect = winRect;
        slot->poolSize = sz;
        slot->winrtDevice = std::move(winrtDev);
        slot->item = std::move(item);
        slot->framePool = std::move(pool);
        slot->session = std::move(session);
        return slot;
    } catch (...) {
        return nullptr;
    }
}

} // namespace

BackdropCapture::BackdropCapture()
    : m_shared(std::make_shared<SharedState>()) {}

BackdropCapture::~BackdropCapture() {
    Shutdown();
}

bool BackdropCapture::HasActiveWindowOverlap() const {
    return m_shared && m_shared->hasOverlap.load(std::memory_order_acquire);
}

void BackdropCapture::StopAllWgcSessions() {
    if (!m_shared) {
        return;
    }
    std::vector<std::unique_ptr<WgcSlot>> oldSlots;
    {
        std::lock_guard<std::mutex> lk(m_shared->wgcMutex);
        oldSlots.swap(m_shared->slots);
        m_shared->hasOverlap.store(false, std::memory_order_release);
    }
    for (auto& s : oldSlots) {
        if (s) {
            s->Close();
        }
    }
}

void BackdropCapture::Shutdown() {
    if (m_shared) {
        m_shared->shuttingDown.store(true, std::memory_order_release);
        StopAllWgcSessions();
    }
    // 重置一个全新的 SharedState，确保 GPU Device Lost 或模块重建渲染资源后 WGC 实时折射可以无损恢复，绝不永久死锁
    m_shared = std::make_shared<SharedState>();
    m_rawRTV.Reset();
    m_rawSRV.Reset();
    m_rawTex.Reset();
    m_width = 0;
    m_height = 0;
    m_lastOverlapScanMs = 0;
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

void BackdropCapture::TryCompositeOverlappingWindows(
    ID3D11Device* d3dDevice,
    ID3D11DeviceContext* d3dCtx,
    RECT barScreenRect,
    UINT widthPx,
    UINT heightPx)
{
    if (!m_shared || m_shared->shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    // 全部 EnumWindows 与 WGC 会话创建/销毁交由共享线程池处理，并通过 shared_ptr 保障绝对无 UAF
    const ULONGLONG now = GetTickCount64();
    if (now - m_lastOverlapScanMs >= 250 && !m_shared->asyncTaskInFlight.exchange(true, std::memory_order_acq_rel)) {
        m_lastOverlapScanMs = now;
        auto shared = m_shared;
        Microsoft::WRL::ComPtr<ID3D11Device> devRef(d3dDevice);
        const DWORD selfPid = GetCurrentProcessId();
        const bool posted = WorkerPool::Instance().Post([shared, devRef, barScreenRect, selfPid]() {
            struct Guard {
                std::atomic<bool>& flag;
                ~Guard() { flag.store(false, std::memory_order_release); }
            } guard{ shared->asyncTaskInFlight };

            if (shared->shuttingDown.load(std::memory_order_acquire)) {
                return;
            }

            OverlapQuery q{};
            q.barRect = barScreenRect;
            q.selfPid = selfPid;
            EnumWindows(&EnumOverlapProc, reinterpret_cast<LPARAM>(&q));

            shared->hasOverlap.store(!q.hits.empty(), std::memory_order_release);

            // 检查现有会话哪些可复用，哪些需要新建
            std::vector<HWND> existingHwnds;
            {
                std::lock_guard<std::mutex> lk(shared->wgcMutex);
                for (const auto& s : shared->slots) {
                    if (s && s->capturedHwnd) {
                        existingHwnds.push_back(s->capturedHwnd);
                    }
                }
            }

            std::vector<std::unique_ptr<WgcSlot>> newlyCreated;
            for (const auto& hit : q.hits) {
                const bool alreadyHeld = std::find(existingHwnds.begin(), existingHwnds.end(), hit.hwnd) != existingHwnds.end();
                if (!alreadyHeld) {
                    if (auto slot = CreateSlotForWindow(devRef.Get(), hit.hwnd, hit.winRect)) {
                        newlyCreated.push_back(std::move(slot));
                    }
                }
            }

            std::vector<std::unique_ptr<WgcSlot>> retired;
            {
                std::lock_guard<std::mutex> lk(shared->wgcMutex);
                if (shared->shuttingDown.load(std::memory_order_acquire)) {
                    retired.swap(shared->slots);
                    for (auto& n : newlyCreated) {
                        retired.push_back(std::move(n));
                    }
                } else {
                    std::vector<std::unique_ptr<WgcSlot>> nextSlots;
                    nextSlots.reserve(q.hits.size());
                    for (const auto& hit : q.hits) {
                        std::unique_ptr<WgcSlot> matched;
                        for (auto& cur : shared->slots) {
                            if (cur && cur->capturedHwnd == hit.hwnd) {
                                cur->windowRect = hit.winRect;
                                matched = std::move(cur);
                                break;
                            }
                        }
                        if (!matched) {
                            for (auto& nc : newlyCreated) {
                                if (nc && nc->capturedHwnd == hit.hwnd) {
                                    matched = std::move(nc);
                                    break;
                                }
                            }
                        }
                        if (matched) {
                            nextSlots.push_back(std::move(matched));
                        }
                    }
                    for (auto& leftover : shared->slots) {
                        if (leftover) retired.push_back(std::move(leftover));
                    }
                    for (auto& leftover : newlyCreated) {
                        if (leftover) retired.push_back(std::move(leftover));
                    }
                    shared->slots.swap(nextSlots);
                }
            }

            for (auto& r : retired) {
                if (r) {
                    r->Close();
                }
            }
        });
        if (!posted) {
            m_shared->asyncTaskInFlight.store(false, std::memory_order_release);
        }
    }

    // UI 线程仅非阻塞 try_lock 读取已就绪 WGC GPU 帧，按 Z 序从底到顶合成，支持左右分屏双窗折射
    std::unique_lock<std::mutex> lk(m_shared->wgcMutex, std::try_to_lock);
    if (!lk.owns_lock() || m_shared->slots.empty()) {
        return;
    }

    for (auto it = m_shared->slots.rbegin(); it != m_shared->slots.rend(); ++it) {
        WgcSlot* slot = it->get();
        if (!slot || !slot->framePool) {
            continue;
        }
        try {
            if (auto frame = slot->framePool.TryGetNextFrame()) {
                const auto contentSz = frame.ContentSize();
                if (contentSz.Width > 0 && contentSz.Height > 0 &&
                    (contentSz.Width != slot->poolSize.Width || contentSz.Height != slot->poolSize.Height) &&
                    slot->winrtDevice) {
                    slot->poolSize = contentSz;
                    slot->framePool.Recreate(
                        slot->winrtDevice,
                        wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                        1,
                        contentSz);
                }
                auto surf = frame.Surface();
                auto access = surf.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                Microsoft::WRL::ComPtr<ID3D11Texture2D> frameTex;
                if (SUCCEEDED(access->GetInterface(IID_PPV_ARGS(&frameTex))) && frameTex) {
                    D3D11_TEXTURE2D_DESC fd{};
                    frameTex->GetDesc(&fd);
                    if (!slot->lastFrameTex || slot->lastFrameW != fd.Width || slot->lastFrameH != fd.Height) {
                        D3D11_TEXTURE2D_DESC copyDesc = fd;
                        copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                        copyDesc.MiscFlags = 0;
                        slot->lastFrameTex.Reset();
                        if (SUCCEEDED(d3dDevice->CreateTexture2D(&copyDesc, nullptr, &slot->lastFrameTex))) {
                            slot->lastFrameW = fd.Width;
                            slot->lastFrameH = fd.Height;
                        }
                    }
                    if (slot->lastFrameTex) {
                        d3dCtx->CopyResource(slot->lastFrameTex.Get(), frameTex.Get());
                    }
                }
                frame.Close();
            }
        } catch (...) {
        }

        if (slot->lastFrameTex && slot->lastFrameW > 0 && slot->lastFrameH > 0) {
            const RECT overlapRc = slot->windowRect;
            RECT inter{};
            if (IntersectRect(&inter, &overlapRc, &barScreenRect)) {
                const LONG srcL = std::clamp<LONG>(inter.left - overlapRc.left, 0, static_cast<LONG>(slot->lastFrameW));
                const LONG srcT = std::clamp<LONG>(inter.top - overlapRc.top, 0, static_cast<LONG>(slot->lastFrameH));
                const LONG dstL = std::clamp<LONG>(inter.left - barScreenRect.left, 0, static_cast<LONG>(widthPx));
                const LONG dstT = std::clamp<LONG>(inter.top - barScreenRect.top, 0, static_cast<LONG>(heightPx));
                const LONG copyW = std::min<LONG>({
                    inter.right - inter.left,
                    static_cast<LONG>(slot->lastFrameW) - srcL,
                    static_cast<LONG>(widthPx) - dstL
                });
                const LONG copyH = std::min<LONG>({
                    inter.bottom - inter.top,
                    static_cast<LONG>(slot->lastFrameH) - srcT,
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
                        slot->lastFrameTex.Get(), 0, &srcBox);
                }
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

    TryCompositeOverlappingWindows(d3dDevice, d3dCtx, barScreenRect, widthPx, heightPx);
    return true;
}

} // namespace lg
