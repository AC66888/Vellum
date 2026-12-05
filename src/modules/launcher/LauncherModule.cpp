#include "modules/launcher/LauncherModule.h"
#include "core/AppContext.h"
#include "core/GlassBackdrop.h"
#include "core/IconCache.h"

#include <shellapi.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace lg {

namespace {
constexpr wchar_t kLauncherOverlayClass[] = L"LiquidGlassLaunchpadOverlay";
constexpr size_t kWorkerCount = 4;

bool PtInRectF(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

// 后台线程光学归一化：
// 1. 裁切多余透明边距并居中缩放到 88% 视框
// 2. 若图标四角均为不透明直角方形（如老应用/部分 Electron 图标），自动应用 macOS 风格 22% 抗锯齿圆角遮罩
bool NormalizeWicToBgra(IWICImagingFactory* wic, IWICBitmapSource* src, UINT targetPx, std::vector<BYTE>& outBgra) {
    if (!wic || !src || targetPx == 0) {
        return false;
    }
    Microsoft::WRL::ComPtr<IWICFormatConverter> preConv;
    if (FAILED(wic->CreateFormatConverter(&preConv)) ||
        FAILED(preConv->Initialize(src, GUID_WICPixelFormat32bppPBGRA,
                                   WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }
    UINT srcW = 0, srcH = 0;
    if (FAILED(preConv->GetSize(&srcW, &srcH)) || srcW == 0 || srcH == 0) {
        return false;
    }

    const UINT srcStride = srcW * 4;
    std::vector<BYTE> pixels(static_cast<size_t>(srcStride) * srcH);
    if (FAILED(preConv->CopyPixels(nullptr, srcStride, static_cast<UINT>(pixels.size()), pixels.data()))) {
        return false;
    }

    UINT minX = srcW, minY = srcH, maxX = 0, maxY = 0;
    bool found = false;
    for (UINT y = 0; y < srcH; ++y) {
        const BYTE* row = pixels.data() + static_cast<size_t>(y) * srcStride;
        for (UINT x = 0; x < srcW; ++x) {
            if (row[x * 4 + 3] > 14) {
                minX = std::min(minX, x);
                minY = std::min(minY, y);
                maxX = std::max(maxX, x);
                maxY = std::max(maxY, y);
                found = true;
            }
        }
    }

    Microsoft::WRL::ComPtr<IWICBitmap> memBmp;
    if (FAILED(wic->CreateBitmapFromMemory(srcW, srcH, GUID_WICPixelFormat32bppPBGRA,
                                           srcStride, static_cast<UINT>(pixels.size()), pixels.data(), &memBmp))) {
        return false;
    }

    Microsoft::WRL::ComPtr<IWICBitmapSource> cropped = memBmp;
    UINT cropW = srcW, cropH = srcH;
    if (found && maxX >= minX && maxY >= minY) {
        UINT bw = maxX - minX + 1;
        UINT bh = maxY - minY + 1;
        UINT side = std::max(bw, bh);
        int cx = static_cast<int>(minX + bw / 2);
        int cy = static_cast<int>(minY + bh / 2);
        int half = static_cast<int>((side + 1) / 2);
        int left = std::clamp(cx - half, 0, static_cast<int>(srcW - 1));
        int top = std::clamp(cy - half, 0, static_cast<int>(srcH - 1));
        int right = std::clamp(left + static_cast<int>(side), left + 1, static_cast<int>(srcW));
        int bottom = std::clamp(top + static_cast<int>(side), top + 1, static_cast<int>(srcH));
        WICRect rc{ left, top, right - left, bottom - top };
        Microsoft::WRL::ComPtr<IWICBitmapClipper> clipper;
        if (SUCCEEDED(wic->CreateBitmapClipper(&clipper)) && SUCCEEDED(clipper->Initialize(memBmp.Get(), &rc))) {
            cropped = clipper;
            cropW = static_cast<UINT>(rc.Width);
            cropH = static_cast<UINT>(rc.Height);
        }
    }

    const UINT innerSz = std::max(static_cast<UINT>(std::lround(targetPx * 0.88)), 1u);
    UINT scaledW = innerSz, scaledH = innerSz;
    if (cropW > cropH) {
        scaledH = std::max(static_cast<UINT>(std::lround(static_cast<double>(innerSz) * cropH / cropW)), 1u);
    } else if (cropH > cropW) {
        scaledW = std::max(static_cast<UINT>(std::lround(static_cast<double>(innerSz) * cropW / cropH)), 1u);
    }

    Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(wic->CreateBitmapScaler(&scaler)) ||
        FAILED(scaler->Initialize(cropped.Get(), scaledW, scaledH, WICBitmapInterpolationModeHighQualityCubic))) {
        return false;
    }

    std::vector<BYTE> scaledBuf(static_cast<size_t>(scaledW) * 4 * scaledH);
    if (FAILED(scaler->CopyPixels(nullptr, scaledW * 4, static_cast<UINT>(scaledBuf.size()), scaledBuf.data()))) {
        return false;
    }

    // 检测内缩 5% 处的四角像素（兼容带 1~2px 抗锯齿边的方形图标），自动施加 macOS 风格 24% 抗锯齿圆角遮罩
    auto alphaAt = [&](UINT x, UINT y) -> BYTE {
        x = std::min(x, scaledW - 1);
        y = std::min(y, scaledH - 1);
        return scaledBuf[(static_cast<size_t>(y) * scaledW + x) * 4 + 3];
    };
    const UINT probe = std::max(1u, std::min(scaledW, scaledH) / 20u);
    if (scaledW >= 16 && scaledH >= 16 &&
        alphaAt(probe, probe) > 180 && alphaAt(scaledW - 1 - probe, probe) > 180 &&
        alphaAt(probe, scaledH - 1 - probe) > 180 && alphaAt(scaledW - 1 - probe, scaledH - 1 - probe) > 180) {
        const float r = static_cast<float>(std::min(scaledW, scaledH)) * 0.24f;
        const float fw = static_cast<float>(scaledW);
        const float fh = static_cast<float>(scaledH);
        for (UINT y = 0; y < scaledH; ++y) {
            float py = static_cast<float>(y) + 0.5f;
            float dy = 0.0f;
            if (py < r) dy = r - py;
            else if (py > fh - r) dy = py - (fh - r);
            if (dy == 0.0f) continue;

            BYTE* row = scaledBuf.data() + static_cast<size_t>(y) * scaledW * 4;
            for (UINT x = 0; x < scaledW; ++x) {
                float px = static_cast<float>(x) + 0.5f;
                float dx = 0.0f;
                if (px < r) dx = r - px;
                else if (px > fw - r) dx = px - (fw - r);
                if (dx == 0.0f) continue;

                float dist = std::sqrt(dx * dx + dy * dy);
                if (dist > r - 0.5f) {
                    float cov = std::clamp(r + 0.5f - dist, 0.0f, 1.0f);
                    BYTE* p = row + x * 4;
                    p[0] = static_cast<BYTE>(std::lround(p[0] * cov));
                    p[1] = static_cast<BYTE>(std::lround(p[1] * cov));
                    p[2] = static_cast<BYTE>(std::lround(p[2] * cov));
                    p[3] = static_cast<BYTE>(std::lround(p[3] * cov));
                }
            }
        }
    }

    const UINT dstStride = targetPx * 4;
    outBgra.assign(static_cast<size_t>(dstStride) * targetPx, 0);
    const UINT offX = (targetPx - scaledW) / 2;
    const UINT offY = (targetPx - scaledH) / 2;
    for (UINT y = 0; y < scaledH; ++y) {
        std::memcpy(
            outBgra.data() + static_cast<size_t>(offY + y) * dstStride + static_cast<size_t>(offX) * 4,
            scaledBuf.data() + static_cast<size_t>(y) * scaledW * 4,
            static_cast<size_t>(scaledW) * 4);
    }
    return true;
}
} // namespace

LauncherModule::~LauncherModule() {
    Shutdown();
}

bool LauncherModule::Init(AppContext& ctx) {
    m_ctx = &ctx;
    m_isLightTheme = ctx.IsLightTheme();
    m_index.Start();
    return true;
}

void LauncherModule::Shutdown() {
    DestroyPanelNow();
    m_index.Stop();
    m_ctx = nullptr;
}

void LauncherModule::Toggle() {
    if (!m_ctx) {
        return;
    }
    if (m_isOpen) {
        if (m_closing) {
            DestroyPanelNow();
        } else {
            CloseAnimated();
        }
    } else {
        OpenPanel();
    }
}

void LauncherModule::CloseAnimated() {
    if (!m_isOpen || m_closing) {
        return;
    }
    m_closing = true;
    m_dirty = true;
    m_openProgress.target = 0.0f;
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

bool LauncherModule::OpenPanel() {
    if (!m_ctx) {
        return false;
    }
    if (m_isOpen && m_overlayHwnd) {
        m_closing = false;
        m_dirty = true;
        m_openProgress.target = 1.0f;
        SetForegroundWindow(m_overlayHwnd);
        SetFocus(m_overlayHwnd);
        m_ctx->RequestFrame();
        return true;
    }

    m_isLightTheme = m_ctx->IsLightTheme();
    HINSTANCE hInst = m_ctx->Instance();

    WNDCLASSEXW wcOverlay{};
    wcOverlay.cbSize = sizeof(wcOverlay);
    wcOverlay.lpfnWndProc = &LauncherModule::OverlayWndProc;
    wcOverlay.hInstance = hInst;
    wcOverlay.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wcOverlay.lpszClassName = kLauncherOverlayClass;
    RegisterClassExW(&wcOverlay);

    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);

    m_overlayHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW,
        kLauncherOverlayClass,
        L"LiquidGlassLaunchpad",
        WS_POPUP,
        0, 0, 100, 100,
        nullptr,
        nullptr,
        hInst,
        this);
    if (!m_overlayHwnd) {
        return false;
    }

    m_dpiScale = static_cast<float>(GetDpiForWindow(m_overlayHwnd)) / 96.0f;
    const float totalDipW = kPanelW + kShadowPad * 2.0f;
    const float totalDipH = kPanelH + kShadowPad * 2.0f;
    m_widthPx = static_cast<int>(std::ceil(totalDipW * m_dpiScale));
    m_heightPx = static_cast<int>(std::ceil(totalDipH * m_dpiScale));

    const int workW = mi.rcWork.right - mi.rcWork.left;
    const int workH = mi.rcWork.bottom - mi.rcWork.top;
    m_baseX = mi.rcWork.left + (workW - m_widthPx) / 2;
    m_baseY = mi.rcWork.top + std::max(12, (workH - m_heightPx) / 2 - static_cast<int>(std::lround(18.0f * m_dpiScale)));

    if (!CreateRenderResources() || !CreateTextFormats()) {
        DestroyPanelNow();
        return false;
    }

    m_query.clear();
    m_currentPage = 0;
    m_selectedIndex = -1;
    m_hoveredIndex = -1;
    m_closeHovered = false;
    m_pageOffset.Snap(0.0f);

    StartIconWorkers();
    UpdateSearchResults();

    m_isOpen = true;
    m_closing = false;
    m_dirty = true;
    m_openProgress.Snap(0.0f);
    m_openProgress.target = 1.0f;

    SyncWindowBounds();
    ShowWindow(m_overlayHwnd, SW_SHOW);
    SetForegroundWindow(m_overlayHwnd);
    SetFocus(m_overlayHwnd);

    m_ctx->RequestFrame();
    return true;
}

void LauncherModule::DestroyPanelNow() {
    StopIconWorkers();
    m_lazyIcons.clear();
    m_requestedIcons.clear();
    m_results.clear();
    m_query.clear();

    m_hintFmt.Reset();
    m_appNameFmt.Reset();
    m_inputFmt.Reset();
    ReleaseRenderResources();

    if (m_overlayHwnd) {
        KillTimer(m_overlayHwnd, kTimerPageDwell);
        DestroyWindow(m_overlayHwnd);
        m_overlayHwnd = nullptr;
    }

    bool wasOpen = m_isOpen;
    m_isOpen = false;
    m_closing = false;
    m_dirty = false;
    m_hoveredIndex = -1;
    m_selectedIndex = -1;
    m_closeHovered = false;

    if (wasOpen && m_ctx) {
        m_ctx->TrimProcessMemory();
    }
}

void LauncherModule::StartIconWorkers() {
    StopIconWorkers();
    m_stopWorkers.store(false, std::memory_order_release);
    m_iconMsgPending.store(false, std::memory_order_release);
    m_iconWorkers.reserve(kWorkerCount);
    for (size_t i = 0; i < kWorkerCount; ++i) {
        m_iconWorkers.emplace_back(&LauncherModule::IconWorkerLoop, this);
    }
}

void LauncherModule::StopIconWorkers() {
    m_stopWorkers.store(true, std::memory_order_release);
    m_iconCv.notify_all();
    for (auto& t : m_iconWorkers) {
        if (t.joinable()) {
            t.join();
        }
    }
    m_iconWorkers.clear();
    std::lock_guard<std::mutex> lock(m_iconMtx);
    m_iconQueue.clear();
    m_readyIcons.clear();
    m_iconMsgPending.store(false, std::memory_order_release);
}

void LauncherModule::PrioritizePageIcons(int page) {
    if (m_results.empty()) {
        return;
    }
    const int pages = PageCount();
    page = std::clamp(page, 0, pages - 1);

    // 预取相邻两页 + 将当前页 18 个图标全部压入队头最高优先级（LIFO）
    auto enqueuePage = [&](int p, bool front) {
        if (p < 0 || p >= pages) {
            return;
        }
        int startIdx = p * kAppsPerPage;
        int endIdx = std::min(static_cast<int>(m_results.size()), startIdx + kAppsPerPage);
        if (front) {
            for (int i = endIdx - 1; i >= startIdx; --i) {
                const auto& path = m_results[static_cast<size_t>(i)].launchPath;
                if (path.empty() || m_lazyIcons.contains(path)) {
                    continue;
                }
                m_requestedIcons.insert(path);
                m_iconQueue.push_front(path);
            }
        } else {
            for (int i = startIdx; i < endIdx; ++i) {
                const auto& path = m_results[static_cast<size_t>(i)].launchPath;
                if (path.empty() || m_lazyIcons.contains(path) || m_requestedIcons.contains(path)) {
                    continue;
                }
                m_requestedIcons.insert(path);
                m_iconQueue.push_back(path);
            }
        }
    };

    {
        std::lock_guard<std::mutex> lock(m_iconMtx);
        enqueuePage(page + 1, false);
        enqueuePage(page + 2, false);
        enqueuePage(page - 1, false);
        enqueuePage(page, true);
    }
    m_iconCv.notify_all();
}

void LauncherModule::IconWorkerLoop() {
    // 必须使用 STA（COINIT_APARTMENTTHREADED），否则 IShellItemImageFactory 与 IShellLinkW 在 .lnk 上易失败或返回白纸图标
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    }

    const UINT iconPx = 64u;
    while (!m_stopWorkers.load(std::memory_order_acquire)) {
        std::wstring path;
        {
            std::unique_lock<std::mutex> lock(m_iconMtx);
            m_iconCv.wait(lock, [this]() {
                return m_stopWorkers.load(std::memory_order_acquire) || !m_iconQueue.empty();
            });
            if (m_stopWorkers.load(std::memory_order_acquire)) {
                break;
            }
            path = std::move(m_iconQueue.front());
            m_iconQueue.pop_front();
        }

        if (!wic || path.empty()) {
            continue;
        }

        DecodedIcon decoded;
        decoded.path = path;
        decoded.width = iconPx;
        decoded.height = iconPx;
        bool ok = false;

        // 1. 解析 .lnk 真实图标路径与目标 exe，彻底避免快捷方式小箭头
        ResolvedAppInfo resolved{};
        std::wstring iconSrc = path;
        int iconIdx = 0;
        bool hasCustomIcon = false;
        if (IconCache::ResolveDroppedFile(path, resolved)) {
            if (!resolved.iconPath.empty() && PathFileExistsW(resolved.iconPath.c_str())) {
                iconSrc = resolved.iconPath;
                iconIdx = resolved.iconIndex;
                hasCustomIcon = true;
            } else if (!resolved.targetPath.empty() && PathFileExistsW(resolved.targetPath.c_str())) {
                iconSrc = resolved.targetPath;
                iconIdx = 0;
            }
        }

        // 2. 优先用 IShellItemImageFactory(256x256) 提取现代 Win11 高清 Fluent 图标（无小箭头、绝非老式 32px 锯齿图标）
        if (!hasCustomIcon) {
            Microsoft::WRL::ComPtr<IShellItemImageFactory> factory;
            if (SUCCEEDED(SHCreateItemFromParsingName(iconSrc.c_str(), nullptr, IID_PPV_ARGS(&factory))) && factory) {
                HBITMAP hBmp = nullptr;
                SIZE reqSz{ 256, 256 };
                if (SUCCEEDED(factory->GetImage(reqSz, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &hBmp)) && hBmp) {
                    Microsoft::WRL::ComPtr<IWICBitmap> wicBmp;
                    if (SUCCEEDED(wic->CreateBitmapFromHBITMAP(hBmp, nullptr, WICBitmapUseAlpha, &wicBmp))) {
                        ok = NormalizeWicToBgra(wic.Get(), wicBmp.Get(), iconPx, decoded.bgra);
                    }
                    DeleteObject(hBmp);
                }
            }
        }

        // 3. 回退 PrivateExtractIconsW(96x96)（适配带独立 .ico / iconIndex 的快捷方式）
        if (!ok) {
            HICON hIcon = nullptr;
            UINT iconId = 0;
            if (PrivateExtractIconsW(iconSrc.c_str(), iconIdx, 96, 96, &hIcon, &iconId, 1, LR_DEFAULTCOLOR) >= 1 && hIcon) {
                Microsoft::WRL::ComPtr<IWICBitmap> wicBmp;
                if (SUCCEEDED(wic->CreateBitmapFromHICON(hIcon, &wicBmp))) {
                    ok = NormalizeWicToBgra(wic.Get(), wicBmp.Get(), iconPx, decoded.bgra);
                }
                DestroyIcon(hIcon);
            }
        }

        // 4. 回退对原 .lnk / 文件 / 文件夹调用 IShellItemImageFactory（适配 UWP / Store 快捷方式）
        if (!ok && iconSrc != path) {
            Microsoft::WRL::ComPtr<IShellItemImageFactory> factory;
            if (SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&factory))) && factory) {
                HBITMAP hBmp = nullptr;
                SIZE reqSz{ 256, 256 };
                if (SUCCEEDED(factory->GetImage(reqSz, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &hBmp)) && hBmp) {
                    Microsoft::WRL::ComPtr<IWICBitmap> wicBmp;
                    if (SUCCEEDED(wic->CreateBitmapFromHBITMAP(hBmp, nullptr, WICBitmapUseAlpha, &wicBmp))) {
                        ok = NormalizeWicToBgra(wic.Get(), wicBmp.Get(), iconPx, decoded.bgra);
                    }
                    DeleteObject(hBmp);
                }
            }
        }

        // 4. 最终兜底 SHGetFileInfoW
        if (!ok) {
            SHFILEINFOW sfi{};
            if (SHGetFileInfoW(path.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON) && sfi.hIcon) {
                Microsoft::WRL::ComPtr<IWICBitmap> wicBmp;
                if (SUCCEEDED(wic->CreateBitmapFromHICON(sfi.hIcon, &wicBmp))) {
                    ok = NormalizeWicToBgra(wic.Get(), wicBmp.Get(), iconPx, decoded.bgra);
                }
                DestroyIcon(sfi.hIcon);
            }
        }

        if (ok && !decoded.bgra.empty() && !m_stopWorkers.load(std::memory_order_acquire)) {
            {
                std::lock_guard<std::mutex> lock(m_iconMtx);
                m_readyIcons.push_back(std::move(decoded));
            }
            // 合并通知，避免每解码一个图标就洪泛一次重绘消息
            if (!m_iconMsgPending.exchange(true, std::memory_order_acq_rel) && m_overlayHwnd) {
                PostMessageW(m_overlayHwnd, kMsgIconReady, 0, 0);
            }
        }
    }

    wic.Reset();
    if (SUCCEEDED(hrCom)) {
        CoUninitialize();
    }
}

void LauncherModule::DrainReadyIcons() {
    m_iconMsgPending.store(false, std::memory_order_release);
    if (!m_d2dContext) {
        return;
    }
    std::vector<DecodedIcon> batch;
    {
        std::lock_guard<std::mutex> lock(m_iconMtx);
        batch.swap(m_readyIcons);
    }
    if (batch.empty()) {
        return;
    }
    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    for (const auto& item : batch) {
        if (item.bgra.empty() || item.width == 0 || item.height == 0 || m_lazyIcons.contains(item.path)) {
            continue;
        }
        if (m_lazyIcons.size() >= 360) {
            break;
        }
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp;
        if (SUCCEEDED(m_d2dContext->CreateBitmap(
                D2D1::SizeU(item.width, item.height),
                item.bgra.data(),
                item.width * 4,
                &props,
                &bmp))) {
            m_lazyIcons[item.path] = bmp;
        }
    }
    m_dirty = true;
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

bool LauncherModule::CreateRenderResources() {
    ReleaseRenderResources();
    if (!m_ctx || !m_overlayHwnd) {
        return false;
    }
    auto& g = m_ctx->Graphics();
    if (!g.CreateD2DDeviceContext(m_d2dContext)) {
        return false;
    }
    if (!g.CreateSwapChainForComposition(static_cast<UINT>(m_widthPx), static_cast<UINT>(m_heightPx), m_swapChain)) {
        return false;
    }
    if (!BindBackBuffer()) {
        return false;
    }

    // 预创建全部常用画刷（悬停/翻页期间 0 分配）
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.97f), &m_fgBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.90f, 0.94f, 1.0f, 0.72f), &m_subBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f), &m_hoverPillBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f), &m_closeBgBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.30f), &m_closeHoverBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.48f), &m_shadowTxtBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f), &m_placeholderBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.95f), &m_dotActiveBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.34f), &m_dotIdleBrush);

    BakeStaticGlassBackground();

    IDCompositionDesktopDevice* dcomp = g.DCompDevice();
    if (!dcomp ||
        FAILED(dcomp->CreateTargetForHwnd(m_overlayHwnd, TRUE, &m_dcompTarget)) ||
        FAILED(dcomp->CreateVisual(&m_dcompVisual)) ||
        FAILED(m_dcompVisual->SetContent(m_swapChain.Get())) ||
        FAILED(m_dcompTarget->SetRoot(m_dcompVisual.Get())) ||
        FAILED(dcomp->Commit())) {
        return false;
    }
    return true;
}

void LauncherModule::BakeStaticGlassBackground() {
    m_cachedGlassBg.Reset();
    if (!m_d2dContext || !m_ctx) {
        return;
    }
    float dpi = 96.0f * m_dpiScale;
    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi,
        dpi);
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> bg;
    if (FAILED(m_d2dContext->CreateBitmap(D2D1::SizeU(static_cast<UINT>(m_widthPx), static_cast<UINT>(m_heightPx)),
                                          nullptr, 0, &props, &bg))) {
        return;
    }

    GridLayout l = ComputeLayout();
    m_d2dContext->SetTarget(bg.Get());
    m_d2dContext->BeginDraw();
    m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
    m_d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    // 1. 仅在面板外沿绘制柔和投影描边环（烘焙一次，绝不遮暗内部高通透液态玻璃）
    struct ShadowRing { float expand; float dy; float sw; float op; };
    static constexpr ShadowRing kRings[] = {
        { 9.0f, 6.0f, 7.0f, 0.040f },
        { 5.0f, 3.8f, 4.8f, 0.070f },
        { 1.8f, 1.8f, 2.8f, 0.105f }
    };
    for (const auto& p : kRings) {
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> sb;
        if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, p.op), &sb))) {
            D2D1_RECT_F sr = D2D1::RectF(
                l.panelRect.left - p.expand,
                l.panelRect.top - p.expand * 0.30f + p.dy,
                l.panelRect.right + p.expand,
                l.panelRect.bottom + p.expand * 0.55f + p.dy);
            float rad = kCornerRadius + p.expand * 0.55f;
            m_d2dContext->DrawRoundedRectangle(D2D1::RoundedRect(sr, rad, rad), sb.Get(), p.sw);
        }
    }

    // 2. 液态玻璃主体（烘焙 1:1 模糊壁纸折射 + 曲面高光 + 1px 渐变描边）
    GlassBackdrop::DrawLiquidGlassSurface(
        m_d2dContext.Get(),
        m_ctx->Graphics().D2DFactory(),
        m_ctx->Graphics().BlurredWallpaper(),
        m_ctx->Graphics().WallpaperMonitorRect(),
        l.panelRect,
        kCornerRadius,
        static_cast<float>(m_baseX) + kShadowPad * m_dpiScale,
        static_cast<float>(m_baseY) + kShadowPad * m_dpiScale,
        m_dpiScale,
        1.0f,
        m_isLightTheme,
        false);

    // 3. 顶部高透液态玻璃搜索框与放大镜图标
    const float srRadius = (l.searchRect.bottom - l.searchRect.top) * 0.5f;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> searchBg, searchRim;
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f), &searchBg);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.56f), &searchRim);
    if (searchBg) {
        m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(l.searchRect, srRadius, srRadius), searchBg.Get());
    }
    if (searchRim) {
        m_d2dContext->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(l.searchRect.left + 0.5f, l.searchRect.top + 0.5f,
                                          l.searchRect.right - 0.5f, l.searchRect.bottom - 0.5f),
                              srRadius - 0.5f, srRadius - 0.5f),
            searchRim.Get(), 1.0f);
    }
    if (m_subBrush) {
        float scx = l.searchRect.left + 20.0f;
        float scy = (l.searchRect.top + l.searchRect.bottom) * 0.5f - 1.0f;
        m_d2dContext->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(scx, scy), 5.8f, 5.8f), m_subBrush.Get(), 1.6f);
        m_d2dContext->DrawLine(D2D1::Point2F(scx + 4.2f, scy + 4.2f), D2D1::Point2F(scx + 8.0f, scy + 8.0f), m_subBrush.Get(), 1.8f);
    }

    if (SUCCEEDED(m_d2dContext->EndDraw())) {
        m_cachedGlassBg = bg;
    }
    m_d2dContext->SetTarget(m_targetBitmap.Get());
}

void LauncherModule::ReleaseRenderResources() {
    m_lazyIcons.clear();
    m_requestedIcons.clear();
    m_dotIdleBrush.Reset();
    m_dotActiveBrush.Reset();
    m_placeholderBrush.Reset();
    m_shadowTxtBrush.Reset();
    m_closeHoverBrush.Reset();
    m_closeBgBrush.Reset();
    m_hoverPillBrush.Reset();
    m_subBrush.Reset();
    m_fgBrush.Reset();
    m_cachedGlassBg.Reset();
    if (m_d2dContext) {
        m_d2dContext->SetTarget(nullptr);
    }
    m_targetBitmap.Reset();
    m_dcompVisual.Reset();
    m_dcompTarget.Reset();
    m_swapChain.Reset();
    m_d2dContext.Reset();
}

bool LauncherModule::BindBackBuffer() {
    if (!m_swapChain || !m_d2dContext) {
        return false;
    }
    m_d2dContext->SetTarget(nullptr);
    m_targetBitmap.Reset();
    Microsoft::WRL::ComPtr<IDXGISurface> surface;
    if (FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&surface)))) {
        return false;
    }
    float dpi = 96.0f * m_dpiScale;
    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi,
        dpi);
    if (FAILED(m_d2dContext->CreateBitmapFromDxgiSurface(surface.Get(), &props, &m_targetBitmap))) {
        return false;
    }
    m_d2dContext->SetDpi(dpi, dpi);
    m_d2dContext->SetTarget(m_targetBitmap.Get());
    return true;
}

bool LauncherModule::CreateTextFormats() {
    if (!m_ctx) {
        return false;
    }
    IDWriteFactory* dw = m_ctx->Graphics().DWriteFactory();
    if (!dw) {
        return false;
    }
    auto makeFmt = [&](float size, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT align,
                       Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) -> bool {
        if (FAILED(dw->CreateTextFormat(L"Segoe UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                        DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &out))) {
            return false;
        }
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        out->SetTextAlignment(align);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
        if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(out.Get(), &ellipsis))) {
            out->SetTrimming(&trim, ellipsis.Get());
        }
        return true;
    };
    return makeFmt(14.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, m_inputFmt) &&
           makeFmt(12.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, m_appNameFmt) &&
           makeFmt(13.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, m_hintFmt);
}

void LauncherModule::SyncWindowBounds() {
    if (!m_overlayHwnd) {
        return;
    }
    SetWindowPos(m_overlayHwnd, HWND_TOP, m_baseX, m_baseY, m_widthPx, m_heightPx, SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

LauncherModule::GridLayout LauncherModule::ComputeLayout() const {
    GridLayout l{};
    l.panelRect = D2D1::RectF(kShadowPad, kShadowPad, kShadowPad + kPanelW, kShadowPad + kPanelH);
    const float searchW = 340.0f;
    const float searchH = 38.0f;
    l.searchRect = D2D1::RectF(
        l.panelRect.left + (kPanelW - searchW) * 0.5f,
        l.panelRect.top + 22.0f,
        l.panelRect.left + (kPanelW + searchW) * 0.5f,
        l.panelRect.top + 22.0f + searchH);
    l.closeBtnRect = D2D1::RectF(
        l.panelRect.right - 44.0f,
        l.panelRect.top + 16.0f,
        l.panelRect.right - 16.0f,
        l.panelRect.top + 44.0f);

    const float padX = 28.0f;
    l.cellW = (kPanelW - padX * 2.0f) / static_cast<float>(kGridCols);
    l.cellH = 126.0f;
    l.iconSize = 52.0f;
    l.gridLeft = l.panelRect.left + padX;
    l.gridTop = l.searchRect.bottom + 20.0f;
    l.dotsY = l.panelRect.bottom - 22.0f;
    return l;
}

int LauncherModule::PageCount() const {
    if (m_results.empty()) {
        return 1;
    }
    return static_cast<int>((m_results.size() + static_cast<size_t>(kAppsPerPage) - 1) / static_cast<size_t>(kAppsPerPage));
}

void LauncherModule::GoToPage(int page) {
    int maxPage = std::max(0, PageCount() - 1);
    int next = std::clamp(page, 0, maxPage);
    if (next == m_currentPage) {
        return;
    }
    m_currentPage = next;
    m_pageOffset.target = static_cast<float>(m_currentPage);
    m_pagePillX.target = static_cast<float>(m_currentPage) * 28.0f;
    m_hoveredIndex = -1;
    m_dirty = true;
    PrioritizePageIcons(m_currentPage);
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

void LauncherModule::UpdateSearchResults() {
    m_results = m_index.Search(m_query, 360);
    m_currentPage = 0;
    m_pageOffset.Snap(0.0f);
    m_pagePillX.Snap(0.0f);
    m_hoveredPageDot = -1;
    m_dwellPendingPage = -1;
    m_selectedIndex = m_results.empty() ? -1 : 0;
    m_hoveredIndex = -1;
    m_dirty = true;
    PrioritizePageIcons(0);
}

void LauncherModule::LaunchIndex(int index) {
    if (index < 0 || static_cast<size_t>(index) >= m_results.size()) {
        return;
    }
    std::wstring path = m_results[static_cast<size_t>(index)].launchPath;
    DestroyPanelNow();

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.lpVerb = L"open";
    sei.lpFile = path.c_str();
    sei.nShow = SW_SHOWNORMAL;
    ShellExecuteExW(&sei);
}

int LauncherModule::HitTestAppCell(float dipX, float dipY) const {
    if (m_results.empty()) {
        return -1;
    }
    GridLayout l = ComputeLayout();
    const float gridRight = l.gridLeft + l.cellW * static_cast<float>(kGridCols);
    const float gridBottom = l.gridTop + l.cellH * static_cast<float>(kGridRows);
    if (dipX < l.gridLeft || dipX >= gridRight || dipY < l.gridTop || dipY >= gridBottom) {
        return -1;
    }
    int col = static_cast<int>((dipX - l.gridLeft) / l.cellW);
    int row = static_cast<int>((dipY - l.gridTop) / l.cellH);
    if (col < 0 || col >= kGridCols || row < 0 || row >= kGridRows) {
        return -1;
    }
    int idx = m_currentPage * kAppsPerPage + row * kGridCols + col;
    if (idx < 0 || static_cast<size_t>(idx) >= m_results.size()) {
        return -1;
    }
    return idx;
}

int LauncherModule::HitTestPageDot(float dipX, float dipY) const {
    int pages = PageCount();
    if (pages <= 1) {
        return -1;
    }
    GridLayout l = ComputeLayout();
    if (std::abs(dipY - l.dotsY) > 15.0f) {
        return -1;
    }
    const float slotW = 28.0f;
    const float totalW = static_cast<float>(pages) * slotW;
    const float startX = l.panelRect.left + (kPanelW - totalW) * 0.5f;
    if (dipX < startX || dipX > startX + totalW) {
        return -1;
    }
    return std::clamp(static_cast<int>((dipX - startX) / slotW), 0, pages - 1);
}

void LauncherModule::OnFullscreenChanged(bool isFullscreen) {
    if (isFullscreen && m_isOpen) {
        DestroyPanelNow();
    }
}

void LauncherModule::OnThemeChanged(bool isLightTheme) {
    m_isLightTheme = isLightTheme;
    if (m_isOpen) {
        BakeStaticGlassBackground();
        m_dirty = true;
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
    }
}

void LauncherModule::OnDisplayChanged() {
    if (m_isOpen) {
        DestroyPanelNow();
    }
}

void LauncherModule::OnDeviceLost() {
    if (m_isOpen) {
        ReleaseRenderResources();
    }
}

void LauncherModule::OnDeviceRestored() {
    if (m_isOpen && CreateRenderResources() && m_ctx) {
        m_dirty = true;
        m_ctx->RequestFrame();
    }
}

bool LauncherModule::OnRenderFrame(float dt) {
    if (!m_isOpen || !m_d2dContext || !m_swapChain || !m_ctx) {
        return false;
    }

    bool animating = m_openProgress.Step(dt, 480.0f, 36.0f);
    if (m_pageOffset.Step(dt, 440.0f, 36.0f)) {
        animating = true;
    }
    if (m_pagePillX.Step(dt, 420.0f, 25.0f)) {
        animating = true;
    }

    float progress = std::clamp(m_openProgress.value, 0.0f, 1.0f);
    if (m_closing && (!animating || progress <= 0.06f)) {
        DestroyPanelNow();
        return false;
    }

    if (!animating && !m_dirty) {
        return false;
    }
    m_dirty = false;

    m_d2dContext->BeginDraw();
    m_d2dContext->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, (1.0f - progress) * 14.0f));
    m_d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    DrawLaunchpad(m_d2dContext.Get(), progress);

    HRESULT hr = m_d2dContext->EndDraw();
    if (SUCCEEDED(hr)) {
        hr = m_swapChain->Present(0, 0);
        if (SUCCEEDED(hr)) {
            if (IDCompositionDesktopDevice* dcomp = m_ctx->Graphics().DCompDevice()) {
                dcomp->Commit();
            }
            return animating;
        }
    }

    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == D2DERR_RECREATE_TARGET) {
        m_ctx->HandleDeviceLost();
    }
    return false;
}

void LauncherModule::DrawLaunchpad(ID2D1DeviceContext* dc, float progress) {
    GridLayout l = ComputeLayout();
    const float alpha = std::clamp(progress, 0.0f, 1.0f);
    if (alpha <= 0.005f) {
        return;
    }

    const float totalDipW = kPanelW + kShadowPad * 2.0f;
    const float totalDipH = kPanelH + kShadowPad * 2.0f;

    // 1. 直接贴入预烘焙液态玻璃底板（单次 GPU DrawBitmap，< 0.1ms，零每帧图层/渐变分配）
    if (m_cachedGlassBg) {
        dc->DrawBitmap(m_cachedGlassBg.Get(), D2D1::RectF(0.0f, 0.0f, totalDipW, totalDipH), alpha);
    }

    // 2. 右上角关闭按钮 ×
    if (m_closeBgBrush && m_closeHoverBrush) {
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(l.closeBtnRect, 10.0f, 10.0f),
            m_closeHovered ? m_closeHoverBrush.Get() : m_closeBgBrush.Get());
    }
    if (m_fgBrush && m_hintFmt) {
        dc->DrawTextW(L"×", 1, m_hintFmt.Get(), l.closeBtnRect, m_fgBrush.Get());
    }

    // 3. 搜索框文字
    if (m_inputFmt && m_fgBrush && m_subBrush) {
        D2D1_RECT_F textR = D2D1::RectF(l.searchRect.left + 36.0f, l.searchRect.top, l.searchRect.right - 16.0f, l.searchRect.bottom);
        if (m_query.empty()) {
            const wchar_t* ph = L"搜索桌面应用与文件（英文 / 拼音首字母）";
            dc->DrawTextW(ph, static_cast<UINT32>(wcslen(ph)), m_inputFmt.Get(), textR, m_subBrush.Get());
        } else {
            std::wstring disp = m_query + L"|";
            dc->DrawTextW(disp.c_str(), static_cast<UINT32>(disp.size()), m_inputFmt.Get(), textR, m_fgBrush.Get());
        }
    }

    // 4. 应用网格（静止时零 PushAxisAlignedClip 开销，翻页时按面板矩形极速裁剪）
    if (m_results.empty()) {
        if (m_hintFmt && m_subBrush) {
            const wchar_t* msg = L"未找到匹配的应用";
            dc->DrawTextW(msg, static_cast<UINT32>(wcslen(msg)), m_hintFmt.Get(),
                          D2D1::RectF(l.panelRect.left, l.gridTop + 40.0f, l.panelRect.right, l.gridTop + 80.0f), m_subBrush.Get());
        }
        return;
    }

    const int pages = PageCount();
    const bool sliding = std::abs(m_pageOffset.value - static_cast<float>(m_currentPage)) > 0.002f;
    if (sliding) {
        dc->PushAxisAlignedClip(l.panelRect, D2D1_ANTIALIAS_MODE_ALIASED);
    }

    const int centerPage = std::clamp(static_cast<int>(std::round(m_pageOffset.value)), 0, pages - 1);
    const int firstDrawPage = sliding ? std::max(0, centerPage - 1) : m_currentPage;
    const int lastDrawPage = sliding ? std::min(pages - 1, centerPage + 1) : m_currentPage;

    for (int page = firstDrawPage; page <= lastDrawPage; ++page) {
        const float offsetX = (static_cast<float>(page) - m_pageOffset.value) * kPanelW;
        const int startIdx = page * kAppsPerPage;
        const int endIdx = std::min(static_cast<int>(m_results.size()), startIdx + kAppsPerPage);

        for (int idx = startIdx; idx < endIdx; ++idx) {
            const int local = idx - startIdx;
            const int row = local / kGridCols;
            const int col = local % kGridCols;

            const float cellX = l.gridLeft + static_cast<float>(col) * l.cellW + offsetX;
            const float cellY = l.gridTop + static_cast<float>(row) * l.cellH;
            const float cx = cellX + l.cellW * 0.5f;
            const float iconCy = cellY + l.cellH * 0.38f;

            const bool isActive = (idx == m_hoveredIndex || idx == m_selectedIndex);
            if (isActive && m_hoverPillBrush) {
                D2D1_RECT_F hiR = D2D1::RectF(cellX + 6.0f, cellY + 4.0f, cellX + l.cellW - 6.0f, cellY + l.cellH - 6.0f);
                dc->FillRoundedRectangle(D2D1::RoundedRect(hiR, 14.0f, 14.0f), m_hoverPillBrush.Get());
            }

            // 纯净直出高清图标（彻底移除图标背后任何黑灰底板方框，直接悬浮在清澈液态玻璃之上）
            const float drawSz = isActive ? 60.0f : 54.0f;
            D2D1_RECT_F iconR = D2D1::RectF(
                cx - drawSz * 0.5f,
                iconCy - drawSz * 0.5f,
                cx + drawSz * 0.5f,
                iconCy + drawSz * 0.5f);

            const auto& app = m_results[static_cast<size_t>(idx)];
            auto it = m_lazyIcons.find(app.launchPath);
            if (it != m_lazyIcons.end() && it->second) {
                dc->DrawBitmap(it->second.Get(), iconR, alpha, D2D1_INTERPOLATION_MODE_LINEAR);
            }

            if (m_appNameFmt) {
                D2D1_RECT_F nameR = D2D1::RectF(cellX + 4.0f, iconCy + l.iconSize * 0.5f + 8.0f,
                                                cellX + l.cellW - 4.0f, cellY + l.cellH - 6.0f);
                if (m_shadowTxtBrush) {
                    D2D1_RECT_F shR = D2D1::RectF(nameR.left, nameR.top + 1.0f, nameR.right, nameR.bottom + 1.0f);
                    dc->DrawTextW(app.name.c_str(), static_cast<UINT32>(app.name.size()), m_appNameFmt.Get(), shR, m_shadowTxtBrush.Get());
                }
                if (m_fgBrush) {
                    dc->DrawTextW(app.name.c_str(), static_cast<UINT32>(app.name.size()), m_appNameFmt.Get(), nameR, m_fgBrush.Get());
                }
            }
        }
    }

    if (sliding) {
        dc->PopAxisAlignedClip();
    }

    // 5. 底部 iOS 26 风格液态滑动页码胶囊（光标滑过即跟随移动，停驻 140ms 自动丝滑翻页）
    if (pages > 1 && m_dotActiveBrush && m_dotIdleBrush && m_closeBgBrush && m_hoverPillBrush) {
        const float slotW = 28.0f;
        const float railW = static_cast<float>(pages) * slotW + 8.0f;
        const float railH = 24.0f;
        const float railL = l.panelRect.left + (kPanelW - railW) * 0.5f;
        const float railT = l.dotsY - railH * 0.5f;
        D2D1_ROUNDED_RECT railRR = D2D1::RoundedRect(D2D1::RectF(railL, railT, railL + railW, railT + railH), 12.0f, 12.0f);
        dc->FillRoundedRectangle(railRR, m_closeBgBrush.Get());
        dc->DrawRoundedRectangle(railRR, m_dotIdleBrush.Get(), 0.8f);

        // 跟随光标的液态滑动胶囊指示器（带速度弹性拉伸）
        float stretch = std::clamp(std::abs(m_pagePillX.velocity) * 0.008f, 0.0f, 5.0f);
        float pillL = railL + 4.0f + m_pagePillX.value - stretch * 0.5f;
        float pillR = pillL + slotW + stretch;
        pillL = std::max(pillL, railL + 2.0f);
        pillR = std::min(pillR, railL + railW - 2.0f);
        D2D1_ROUNDED_RECT pillRR = D2D1::RoundedRect(D2D1::RectF(pillL, railT + 2.0f, pillR, railT + railH - 2.0f), 10.0f, 10.0f);
        dc->FillRoundedRectangle(pillRR, m_hoverPillBrush.Get());
        dc->DrawRoundedRectangle(pillRR, m_dotActiveBrush.Get(), 0.9f);

        const int hiPage = (m_hoveredPageDot >= 0) ? m_hoveredPageDot : m_currentPage;
        for (int p = 0; p < pages; ++p) {
            float sx = railL + 4.0f + static_cast<float>(p) * slotW;
            wchar_t numBuf[8]{};
            swprintf_s(numBuf, L"%d", p + 1);
            if (m_appNameFmt) {
                dc->DrawTextW(numBuf, static_cast<UINT32>(wcslen(numBuf)), m_appNameFmt.Get(),
                              D2D1::RectF(sx, railT, sx + slotW, railT + railH),
                              (p == hiPage) ? m_fgBrush.Get() : m_subBrush.Get());
            }
        }
    }
}

LRESULT CALLBACK LauncherModule::OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    LauncherModule* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<LauncherModule*>(cs->lpCreateParams);
        if (self) {
            self->m_overlayHwnd = hwnd;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<LauncherModule*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        return self->HandleMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT LauncherModule::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case kMsgIconReady:
        DrainReadyIcons();
        return 0;

    case WM_CHAR: {
        wchar_t ch = static_cast<wchar_t>(wParam);
        if (ch == L'\r') {
            if (m_selectedIndex >= 0) {
                LaunchIndex(m_selectedIndex);
            } else if (!m_results.empty()) {
                LaunchIndex(m_currentPage * kAppsPerPage);
            }
            return 0;
        }
        if (ch == L'\b') {
            if (!m_query.empty()) {
                m_query.pop_back();
                UpdateSearchResults();
                if (m_ctx) {
                    m_ctx->RequestFrame();
                }
            }
            return 0;
        }
        if (ch >= 0x20 && m_query.size() < 64) {
            m_query.push_back(ch);
            UpdateSearchResults();
            if (m_ctx) {
                m_ctx->RequestFrame();
            }
            return 0;
        }
        break;
    }

    case WM_KEYDOWN: {
        if (wParam == VK_ESCAPE) {
            CloseAnimated();
            return 0;
        }
        if (wParam == VK_PRIOR) {
            GoToPage(m_currentPage - 1);
            return 0;
        }
        if (wParam == VK_NEXT) {
            GoToPage(m_currentPage + 1);
            return 0;
        }
        if (!m_results.empty()) {
            const int total = static_cast<int>(m_results.size());
            if (wParam == VK_RIGHT) {
                if (m_selectedIndex < 0) {
                    GoToPage(m_currentPage + 1);
                } else {
                    m_selectedIndex = std::min(m_selectedIndex + 1, total - 1);
                    m_dirty = true;
                    GoToPage(m_selectedIndex / kAppsPerPage);
                    if (m_ctx) m_ctx->RequestFrame();
                }
                return 0;
            }
            if (wParam == VK_LEFT) {
                if (m_selectedIndex < 0) {
                    GoToPage(m_currentPage - 1);
                } else {
                    m_selectedIndex = std::max(m_selectedIndex - 1, 0);
                    m_dirty = true;
                    GoToPage(m_selectedIndex / kAppsPerPage);
                    if (m_ctx) m_ctx->RequestFrame();
                }
                return 0;
            }
            if (wParam == VK_DOWN) {
                m_selectedIndex = (m_selectedIndex < 0) ? 0 : std::min(m_selectedIndex + kGridCols, total - 1);
                m_dirty = true;
                GoToPage(m_selectedIndex / kAppsPerPage);
                if (m_ctx) m_ctx->RequestFrame();
                return 0;
            }
            if (wParam == VK_UP) {
                m_selectedIndex = (m_selectedIndex < 0) ? 0 : std::max(m_selectedIndex - kGridCols, 0);
                m_dirty = true;
                GoToPage(m_selectedIndex / kAppsPerPage);
                if (m_ctx) m_ctx->RequestFrame();
                return 0;
            }
        }
        break;
    }

    case WM_MOUSEMOVE: {
        m_mouseDipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        m_mouseDipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        GridLayout l = ComputeLayout();
        bool closeHov = PtInRectF(l.closeBtnRect, m_mouseDipX, m_mouseDipY);
        int hit = HitTestAppCell(m_mouseDipX, m_mouseDipY);
        int dotHit = HitTestPageDot(m_mouseDipX, m_mouseDipY);
        bool changed = (hit != m_hoveredIndex || closeHov != m_closeHovered || dotHit != m_hoveredPageDot);

        if (dotHit != m_hoveredPageDot) {
            m_hoveredPageDot = dotHit;
            if (dotHit >= 0) {
                m_pagePillX.target = static_cast<float>(dotHit) * 28.0f;
                if (dotHit != m_currentPage) {
                    m_dwellPendingPage = dotHit;
                    SetTimer(m_overlayHwnd, kTimerPageDwell, 140, nullptr);
                } else {
                    m_dwellPendingPage = -1;
                    KillTimer(m_overlayHwnd, kTimerPageDwell);
                }
            } else {
                m_dwellPendingPage = -1;
                KillTimer(m_overlayHwnd, kTimerPageDwell);
                m_pagePillX.target = static_cast<float>(m_currentPage) * 28.0f;
            }
        }

        if (changed) {
            m_hoveredIndex = hit;
            m_closeHovered = closeHov;
            if (hit >= 0) {
                m_selectedIndex = hit;
            }
            m_dirty = true;
            if (m_ctx) {
                m_ctx->RequestFrame();
            }
        }
        return 0;
    }

    case WM_TIMER:
        if (wParam == kTimerPageDwell) {
            KillTimer(m_overlayHwnd, kTimerPageDwell);
            if (m_dwellPendingPage >= 0 && m_dwellPendingPage != m_currentPage) {
                GoToPage(m_dwellPendingPage);
            }
            m_dwellPendingPage = -1;
        }
        return 0;

    case WM_LBUTTONUP: {
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        GridLayout l = ComputeLayout();
        if (!PtInRectF(l.panelRect, dipX, dipY) || PtInRectF(l.closeBtnRect, dipX, dipY)) {
            CloseAnimated();
            return 0;
        }
        if (PtInRectF(l.searchRect, dipX, dipY)) {
            return 0;
        }
        int dot = HitTestPageDot(dipX, dipY);
        if (dot >= 0) {
            GoToPage(dot);
            return 0;
        }
        int hit = HitTestAppCell(dipX, dipY);
        if (hit >= 0) {
            LaunchIndex(hit);
            return 0;
        }
        return 0;
    }

    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        if (delta > 0) {
            GoToPage(m_currentPage - 1);
        } else if (delta < 0) {
            GoToPage(m_currentPage + 1);
        }
        return 0;
    }

    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE) {
            CloseAnimated();
        }
        return 0;

    case WM_KILLFOCUS:
    case WM_CLOSE:
        CloseAnimated();
        return 0;

    default:
        break;
    }
    return DefWindowProcW(m_overlayHwnd, msg, wParam, lParam);
}

} // namespace lg
