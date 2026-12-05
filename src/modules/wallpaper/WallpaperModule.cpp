#include "modules/wallpaper/WallpaperModule.h"
#include "core/AppContext.h"

#include <d3d10.h>
#include <dwmapi.h>
#include <oleauto.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <wtsapi32.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cwctype>
#include <filesystem>

namespace lg {

namespace {
constexpr wchar_t kWallpaperClassName[] = L"LiquidGlassWallpaperHost";

struct WorkerWSearch {
    HWND workerW = nullptr;
};

BOOL CALLBACK EnumWorkerWProc(HWND hwnd, LPARAM lParam) {
    HWND defView = FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr);
    if (defView != nullptr) {
        auto* res = reinterpret_cast<WorkerWSearch*>(lParam);
        res->workerW = FindWindowExW(nullptr, hwnd, L"WorkerW", nullptr);
    }
    return TRUE;
}

struct OcclusionQuery {
    RECT workArea{};
    DWORD ownPid = 0;
    bool occluded = false;
};

BOOL CALLBACK EnumOcclusionProc(HWND hwnd, LPARAM lParam) {
    auto* q = reinterpret_cast<OcclusionQuery*>(lParam);
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
        return TRUE;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == q->ownPid) {
        return TRUE;
    }
    if (GetWindow(hwnd, GW_OWNER) != nullptr) {
        return TRUE;
    }
    LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((exStyle & WS_EX_TOOLWINDOW) != 0) {
        return TRUE;
    }
    BOOL cloaked = FALSE;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) {
        return TRUE;
    }

    wchar_t cls[64]{};
    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
    if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
        wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0) {
        return TRUE;
    }

    if (IsZoomed(hwnd)) {
        HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        HMONITOR hPrimary = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
        if (hMon == hPrimary) {
            q->occluded = true;
            return FALSE;
        }
    }

    RECT rc{};
    if (GetWindowRect(hwnd, &rc)) {
        RECT inter{};
        if (IntersectRect(&inter, &rc, &q->workArea)) {
            long long workPixels = static_cast<long long>(q->workArea.right - q->workArea.left) *
                                   static_cast<long long>(q->workArea.bottom - q->workArea.top);
            long long covPixels = static_cast<long long>(inter.right - inter.left) *
                                  static_cast<long long>(inter.bottom - inter.top);
            if (workPixels > 0 && covPixels * 100 >= workPixels * 95) {
                q->occluded = true;
                return FALSE;
            }
        }
    }
    return TRUE;
}

} // namespace

class WallpaperModule::MediaEngineNotify final : public IMFMediaEngineNotify {
public:
    MediaEngineNotify(HWND hwnd, UINT msg)
        : m_hwnd(hwnd)
        , m_msg(msg) {}

    void Detach() { m_hwnd = nullptr; }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(++m_refCount);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        ULONG c = static_cast<ULONG>(--m_refCount);
        if (c == 0) {
            delete this;
        }
        return c;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEngineNotify)) {
            *ppv = static_cast<IMFMediaEngineNotify*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE EventNotify(DWORD evt, DWORD_PTR param1, DWORD param2) override {
        HWND hwnd = m_hwnd;
        if (hwnd) {
            PostMessageW(hwnd, m_msg, static_cast<WPARAM>(evt), static_cast<LPARAM>(param1 ? param1 : param2));
        }
        return S_OK;
    }

private:
    std::atomic<long> m_refCount{ 1 };
    HWND m_hwnd = nullptr;
    UINT m_msg = 0;
};

WallpaperModule::WallpaperModule() = default;

WallpaperModule::~WallpaperModule() {
    Shutdown();
}

bool WallpaperModule::Init(AppContext& ctx) {
    m_ctx = &ctx;
    const auto& wp = ctx.ConfigMgr().Config().wallpaper;
    m_enabled = wp.enabled;
    m_path = wp.path;
    m_fitMode = wp.fitMode;
    m_volume = wp.volume;
    m_isFullscreen = ctx.IsFullscreen();

    // 未启用壁纸时不初始化 Media Foundation 也不创建 WorkerW 窗口，零常驻开销
    if (m_enabled && !m_path.empty() && PathFileExistsW(m_path.c_str())) {
        StartWallpaper();
    }
    return true;
}

void WallpaperModule::Shutdown() {
    StopWallpaper(true);
    m_ctx = nullptr;
}

void WallpaperModule::SetEnabled(bool enabled) {
    if (!m_ctx) {
        return;
    }
    m_enabled = enabled;
    m_ctx->ConfigMgr().Config().wallpaper.enabled = enabled;
    m_ctx->ConfigMgr().Save();

    if (m_enabled && !m_path.empty() && PathFileExistsW(m_path.c_str())) {
        StartWallpaper();
    } else {
        StopWallpaper(true);
    }
}

void WallpaperModule::SetWallpaperPath(const std::wstring& path) {
    if (!m_ctx) {
        return;
    }
    m_path = path;
    m_ctx->ConfigMgr().Config().wallpaper.path = path;
    if (!path.empty()) {
        m_enabled = true;
        m_ctx->ConfigMgr().Config().wallpaper.enabled = true;
    }
    m_ctx->ConfigMgr().Save();

    StopWallpaper(false);
    if (m_enabled && !m_path.empty() && PathFileExistsW(m_path.c_str())) {
        StartWallpaper();
    } else {
        RestoreSystemWallpaper();
    }
}

void WallpaperModule::SetFitMode(int fitMode) {
    if (!m_ctx) {
        return;
    }
    m_fitMode = std::clamp(fitMode, 0, 2);
    m_ctx->ConfigMgr().Config().wallpaper.fitMode = m_fitMode;
    m_ctx->ConfigMgr().Save();

    if (m_hwnd) {
        if (!m_isVideo) {
            RenderStaticImage();
        } else {
            m_ctx->RequestFrame();
        }
    }
}

void WallpaperModule::SetVolume(float volume01) {
    if (!m_ctx) {
        return;
    }
    m_volume = std::clamp(volume01, 0.0f, 1.0f);
    m_ctx->ConfigMgr().Config().wallpaper.volume = m_volume;
    m_ctx->ConfigMgr().Save();

    if (m_mediaEngine) {
        m_mediaEngine->SetMuted(m_volume <= 0.001f ? TRUE : FALSE);
        m_mediaEngine->SetVolume(static_cast<double>(m_volume));
    }
}

void WallpaperModule::RestoreSystemWallpaper() {
    if (m_ctx) {
        m_enabled = false;
        m_ctx->ConfigMgr().Config().wallpaper.enabled = false;
        m_ctx->ConfigMgr().Save();
    }
    StopWallpaper(true);
}

bool WallpaperModule::IsVideoFile(const std::wstring& path) {
    std::wstring ext = std::filesystem::path(path).extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(std::towlower(c));
    });
    return ext == L".mp4" || ext == L".webm" || ext == L".mkv" || ext == L".mov" || ext == L".wmv" || ext == L".avi";
}

HWND WallpaperModule::FindWorkerWHost() {
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (!progman) {
        return nullptr;
    }
    DWORD_PTR result = 0;
    SendMessageTimeoutW(progman, 0x052C, 0xD, 0x1, SMTO_NORMAL, 1000, &result);

    WorkerWSearch search{};
    EnumWindows(&EnumWorkerWProc, reinterpret_cast<LPARAM>(&search));
    if (search.workerW) {
        return search.workerW;
    }
    return progman;
}

bool WallpaperModule::IsDesktopOccludedByMaximizedWindow() {
    HMONITOR hPrimary = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hPrimary, &mi)) {
        return false;
    }
    OcclusionQuery q;
    q.workArea = mi.rcWork;
    q.ownPid = GetCurrentProcessId();
    EnumWindows(&EnumOcclusionProc, reinterpret_cast<LPARAM>(&q));
    return q.occluded;
}

RECT WallpaperModule::ComputeFitRect(UINT srcW, UINT srcH, UINT dstW, UINT dstH, int fitMode) {
    if (srcW == 0 || srcH == 0 || dstW == 0 || dstH == 0) {
        return RECT{ 0, 0, static_cast<LONG>(dstW), static_cast<LONG>(dstH) };
    }
    double sw = static_cast<double>(srcW);
    double sh = static_cast<double>(srcH);
    double dw = static_cast<double>(dstW);
    double dh = static_cast<double>(dstH);

    double scale = 1.0;
    if (fitMode == 0) { // Fill (Cover)
        scale = std::max(dw / sw, dh / sh);
    } else if (fitMode == 1) { // Fit (Contain)
        scale = std::min(dw / sw, dh / sh);
    } else { // Center
        scale = std::min(1.0, std::min(dw / sw, dh / sh));
    }

    int rw = static_cast<int>(std::lround(sw * scale));
    int rh = static_cast<int>(std::lround(sh * scale));
    int left = (static_cast<int>(dstW) - rw) / 2;
    int top = (static_cast<int>(dstH) - rh) / 2;
    return RECT{ left, top, left + rw, top + rh };
}

bool WallpaperModule::CreateHostWindow() {
    if (!m_ctx) {
        return false;
    }
    m_workerW = FindWorkerWHost();
    if (!m_workerW) {
        return false;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &WallpaperModule::WndProc;
    wc.hInstance = m_ctx->Instance();
    wc.lpszClassName = kWallpaperClassName;
    RegisterClassExW(&wc);

    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);
    m_widthPx = static_cast<UINT>(std::max<LONG>(mi.rcMonitor.right - mi.rcMonitor.left, 1));
    m_heightPx = static_cast<UINT>(std::max<LONG>(mi.rcMonitor.bottom - mi.rcMonitor.top, 1));

    m_hwnd = CreateWindowExW(
        WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        kWallpaperClassName,
        L"LiquidGlassWallpaper",
        WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
        0, 0,
        static_cast<int>(m_widthPx),
        static_cast<int>(m_heightPx),
        m_workerW,
        nullptr,
        m_ctx->Instance(),
        this);
    if (!m_hwnd) {
        return false;
    }

    m_wtsRegistered = WTSRegisterSessionNotification(m_hwnd, NOTIFY_FOR_THIS_SESSION) != FALSE;
    m_powerNotify = RegisterPowerSettingNotification(m_hwnd, &GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_WINDOW_HANDLE);
    return true;
}

bool WallpaperModule::CreateSwapChainResources() {
    ReleaseSwapChainResources();
    if (!m_ctx || !m_hwnd) {
        return false;
    }
    auto& g = m_ctx->Graphics();
    if (!g.CreateSwapChainForHwnd(m_hwnd, m_widthPx, m_heightPx, m_swapChain)) {
        return false;
    }
    if (!g.CreateD2DDeviceContext(m_d2dContext)) {
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGISurface> surface;
    if (FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&surface)))) {
        return false;
    }
    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
    if (FAILED(m_d2dContext->CreateBitmapFromDxgiSurface(surface.Get(), &props, &m_targetBitmap))) {
        return false;
    }
    m_d2dContext->SetTarget(m_targetBitmap.Get());
    return true;
}

void WallpaperModule::ReleaseSwapChainResources() {
    m_staticBitmap.Reset();
    if (m_d2dContext) {
        m_d2dContext->SetTarget(nullptr);
    }
    m_targetBitmap.Reset();
    m_d2dContext.Reset();
    m_swapChain.Reset();
}

bool WallpaperModule::LoadStaticImage(const std::wstring& path) {
    m_staticBitmap.Reset();
    if (!m_ctx || !m_d2dContext) {
        return false;
    }
    IWICImagingFactory* wic = m_ctx->Graphics().WICFactory();
    if (!wic) {
        return false;
    }

    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder))) {
        return false;
    }
    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) {
        return false;
    }

    Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv))) {
        return false;
    }
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }

    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(m_d2dContext->CreateBitmapFromWicBitmap(conv.Get(), &props, &m_staticBitmap))) {
        return false;
    }
    return true;
}

void WallpaperModule::RenderStaticImage() {
    if (!m_d2dContext || !m_swapChain || !m_staticBitmap) {
        return;
    }
    D2D1_SIZE_U sz = m_staticBitmap->GetPixelSize();
    RECT dst = ComputeFitRect(sz.width, sz.height, m_widthPx, m_heightPx, m_fitMode);

    m_d2dContext->BeginDraw();
    m_d2dContext->Clear(D2D1::ColorF(0.04f, 0.05f, 0.08f, 1.0f));
    D2D1_RECT_F destF = D2D1::RectF(
        static_cast<float>(dst.left),
        static_cast<float>(dst.top),
        static_cast<float>(dst.right),
        static_cast<float>(dst.bottom));
    m_d2dContext->DrawBitmap(m_staticBitmap.Get(), destF, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    if (SUCCEEDED(m_d2dContext->EndDraw())) {
        m_swapChain->Present(0, 0);
    }
}

bool WallpaperModule::StartVideoEngine(const std::wstring& path) {
    StopVideoEngine();
    if (!m_ctx || !m_hwnd) {
        return false;
    }

    ID3D11Device* d3d = m_ctx->Graphics().D3DDevice();
    if (!d3d) {
        return false;
    }

    // 启用 D3D11 多线程保护，供 Media Foundation 硬解线程安全共享同一设备
    Microsoft::WRL::ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(d3d->QueryInterface(IID_PPV_ARGS(&mt))) && mt) {
        mt->SetMultithreadProtected(TRUE);
    }

    if (FAILED(MFStartup(MF_VERSION))) {
        return false;
    }
    m_mfStarted = true;

    UINT resetToken = 0;
    if (FAILED(MFCreateDXGIDeviceManager(&resetToken, &m_dxgiManager)) || !m_dxgiManager) {
        StopVideoEngine();
        return false;
    }
    if (FAILED(m_dxgiManager->ResetDevice(d3d, resetToken))) {
        StopVideoEngine();
        return false;
    }

    Microsoft::WRL::ComPtr<IMFMediaEngineClassFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) {
        StopVideoEngine();
        return false;
    }

    Microsoft::WRL::ComPtr<IMFAttributes> attrs;
    if (FAILED(MFCreateAttributes(&attrs, 4))) {
        StopVideoEngine();
        return false;
    }

    m_notify.Attach(new MediaEngineNotify(m_hwnd, kMsgMediaEvent));
    attrs->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, m_notify.Get());
    attrs->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, m_dxgiManager.Get());
    attrs->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);

    if (FAILED(factory->CreateInstance(MF_MEDIA_ENGINE_REAL_TIME_MODE, attrs.Get(), &m_mediaEngine)) || !m_mediaEngine) {
        StopVideoEngine();
        return false;
    }

    m_mediaEngine->SetLoop(TRUE);
    m_mediaEngine->SetMuted(m_volume <= 0.001f ? TRUE : FALSE);
    m_mediaEngine->SetVolume(static_cast<double>(m_volume));
    m_mediaEngine->SetAutoPlay(TRUE);

    BSTR bstrUrl = SysAllocString(path.c_str());
    if (!bstrUrl) {
        StopVideoEngine();
        return false;
    }
    HRESULT hr = m_mediaEngine->SetSource(bstrUrl);
    SysFreeString(bstrUrl);
    if (FAILED(hr)) {
        StopVideoEngine();
        return false;
    }

    m_videoReady = false;
    return true;
}

void WallpaperModule::StopVideoEngine() {
    m_videoReady = false;
    if (m_notify) {
        m_notify->Detach();
    }
    if (m_mediaEngine) {
        m_mediaEngine->Shutdown();
        m_mediaEngine.Reset();
    }
    m_notify.Reset();
    m_dxgiManager.Reset();
    if (m_mfStarted) {
        MFShutdown();
        m_mfStarted = false;
    }
}

bool WallpaperModule::StartWallpaper() {
    StopWallpaper(false);
    if (!m_ctx || m_path.empty() || !PathFileExistsW(m_path.c_str())) {
        return false;
    }
    if (!CreateHostWindow() || !CreateSwapChainResources()) {
        StopWallpaper(false);
        return false;
    }

    m_isVideo = IsVideoFile(m_path);
    if (m_isVideo) {
        if (!StartVideoEngine(m_path)) {
            StopWallpaper(false);
            return false;
        }
        EvaluatePauseState();
    } else {
        if (!LoadStaticImage(m_path)) {
            StopWallpaper(false);
            return false;
        }
        RenderStaticImage();
        m_ctx->TrimProcessMemory();
    }
    return true;
}

void WallpaperModule::StopWallpaper(bool restoreDesktopRepaint) {
    StopVideoEngine();
    ReleaseSwapChainResources();

    if (m_powerNotify) {
        UnregisterPowerSettingNotification(m_powerNotify);
        m_powerNotify = nullptr;
    }
    if (m_hwnd) {
        if (m_wtsRegistered) {
            WTSUnRegisterSessionNotification(m_hwnd);
            m_wtsRegistered = false;
        }
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }

    if (restoreDesktopRepaint && m_workerW) {
        InvalidateRect(m_workerW, nullptr, TRUE);
        // 触发系统刷新用户原本的壁纸
        wchar_t curWall[MAX_PATH]{};
        if (SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, curWall, 0)) {
            SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, curWall, SPIF_SENDCHANGE);
        }
    }
    m_workerW = nullptr;
    m_isVideo = false;
    m_paused = false;

    if (m_ctx) {
        m_ctx->TrimProcessMemory();
    }
}

void WallpaperModule::EvaluatePauseState() {
    if (!m_isVideo || !m_mediaEngine) {
        return;
    }
    bool shouldPause = m_isFullscreen || m_isSessionLocked || m_isDisplayOff || IsDesktopOccludedByMaximizedWindow();
    if (shouldPause == m_paused) {
        return;
    }
    m_paused = shouldPause;
    if (m_paused) {
        m_mediaEngine->Pause();
    } else if (m_videoReady) {
        m_mediaEngine->Play();
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
    }
}

void WallpaperModule::OnFullscreenChanged(bool isFullscreen) {
    m_isFullscreen = isFullscreen;
    EvaluatePauseState();
}

void WallpaperModule::OnRunningAppsChanged() {
    EvaluatePauseState();
}

void WallpaperModule::OnDisplayChanged() {
    if (m_enabled && m_hwnd) {
        StartWallpaper();
    }
}

void WallpaperModule::OnDeviceLost() {
    StopVideoEngine();
    ReleaseSwapChainResources();
}

void WallpaperModule::OnDeviceRestored() {
    if (m_enabled && !m_path.empty()) {
        StartWallpaper();
    }
}

bool WallpaperModule::OnRenderFrame(float /*dt*/) {
    if (!m_enabled || !m_isVideo || !m_videoReady || m_paused || !m_mediaEngine || !m_swapChain) {
        return false;
    }

    LONGLONG pts = 0;
    if (m_mediaEngine->OnVideoStreamTick(&pts) == S_OK) {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> backBuffer;
        if (SUCCEEDED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) && backBuffer) {
            DWORD vw = 0;
            DWORD vh = 0;
            m_mediaEngine->GetNativeVideoSize(&vw, &vh);
            RECT dst = ComputeFitRect(vw, vh, m_widthPx, m_heightPx, m_fitMode);
            MFARGB bg{ 0, 0, 0, 255 };
            if (SUCCEEDED(m_mediaEngine->TransferVideoFrame(backBuffer.Get(), nullptr, &dst, &bg))) {
                HRESULT hr = m_swapChain->Present(0, 0);
                if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
                    if (m_ctx) {
                        m_ctx->HandleDeviceLost();
                    }
                    return false;
                }
            }
        }
    }

    // 仅在视频实际播放且未被遮挡时继续按 VSync 刷新
    return !m_paused;
}

LRESULT CALLBACK WallpaperModule::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    WallpaperModule* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<WallpaperModule*>(cs->lpCreateParams);
        if (self) {
            self->m_hwnd = hwnd;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<WallpaperModule*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        return self->HandleMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT WallpaperModule::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case kMsgMediaEvent: {
        DWORD evt = static_cast<DWORD>(wParam);
        if (evt == MF_MEDIA_ENGINE_EVENT_CANPLAY || evt == MF_MEDIA_ENGINE_EVENT_LOADEDDATA) {
            m_videoReady = true;
            EvaluatePauseState();
            if (!m_paused && m_mediaEngine) {
                m_mediaEngine->Play();
                if (m_ctx) {
                    m_ctx->RequestFrame();
                }
            }
        }
        return 0;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(m_hwnd, &ps);
        if (!m_isVideo && m_staticBitmap) {
            RenderStaticImage();
        }
        EndPaint(m_hwnd, &ps);
        return 0;
    }

    case WM_WTSSESSION_CHANGE:
        if (wParam == WTS_SESSION_LOCK) {
            m_isSessionLocked = true;
            EvaluatePauseState();
        } else if (wParam == WTS_SESSION_UNLOCK) {
            m_isSessionLocked = false;
            EvaluatePauseState();
        }
        return 0;

    case WM_POWERBROADCAST:
        if (wParam == PBT_POWERSETTINGCHANGE && lParam != 0) {
            auto* setting = reinterpret_cast<POWERBROADCAST_SETTING*>(lParam);
            if (setting->PowerSetting == GUID_CONSOLE_DISPLAY_STATE && setting->DataLength >= sizeof(DWORD)) {
                DWORD state = *reinterpret_cast<const DWORD*>(setting->Data);
                m_isDisplayOff = (state == 0);
                EvaluatePauseState();
            }
        }
        return TRUE;

    default:
        return DefWindowProcW(m_hwnd, msg, wParam, lParam);
    }
}

} // namespace lg
