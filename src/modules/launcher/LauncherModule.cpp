#include "modules/launcher/LauncherModule.h"
#include "core/AppContext.h"
#include "core/WorkerPool.h"
#include "core/GlassBackdrop.h"
#include "core/IconCache.h"

#include <imm.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <windowsx.h>
#pragma comment(lib, "Imm32.lib")
#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>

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
    ctx.RegisterTransientPopupCloser(this, [this]() {
        if (m_isOpen) DestroyPanelNow();
    });
    m_index.Start();
    return true;
}

void LauncherModule::Shutdown() {
    if (m_ctx) {
        m_ctx->UnregisterTransientPopupCloser(this);
    }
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

    m_ctx->NotifyTransientPopupOpened(this);
    m_overlayHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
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
    m_baseX = mi.rcWork.left + (workW - m_widthPx) / 2;
    // Lucent 风格：锚定于底部悬浮胶囊底栏正上方，操作路径最短
    const int barLiftPx = static_cast<int>(std::lround(62.0f * m_dpiScale));
    m_baseY = std::max(static_cast<int>(mi.rcWork.top) + 12,
                       static_cast<int>(mi.rcMonitor.bottom) - m_heightPx - barLiftPx);
    if (m_userDisplayName.empty()) {
        wchar_t ubuf[128]{};
        DWORD usz = ARRAYSIZE(ubuf);
        if (GetUserNameW(ubuf, &usz) && ubuf[0] != L'\0') {
            m_userDisplayName = ubuf;
        } else {
            m_userDisplayName = L"User";
        }
    }
    m_ctx->ApplyCaptureAffinity(m_overlayHwnd);

    // 关键修复：必须先将窗口定位到最终居中坐标 (m_baseX, m_baseY)，再创建渲染资源与捕获背景，
    // 彻底消除窗口仍在 (0,0) 时截到屏幕左上角天空导致的背景错位断层！
    SyncWindowBounds();

    if (!CreateRenderResources() || !CreateTextFormats()) {
        DestroyPanelNow();
        return false;
    }

    m_query.clear();
    m_imeCompStr.clear();
    m_queryAllSelected = false;
    m_caretVisible = true;
    m_clearSearchHovered = false;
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
    // 绕过 Dock (WS_EX_NOACTIVATE) 触发时的前台焦点锁，确保开台即可直接盲打搜索
    AllowSetForegroundWindow(ASFW_ANY);
    const HWND fg = GetForegroundWindow();
    const DWORD fgTid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    const DWORD myTid = GetCurrentThreadId();
    if (fgTid != 0 && fgTid != myTid) {
        AttachThreadInput(myTid, fgTid, TRUE);
    }
    BringWindowToTop(m_overlayHwnd);
    SetForegroundWindow(m_overlayHwnd);
    SetFocus(m_overlayHwnd);
    if (fgTid != 0 && fgTid != myTid) {
        AttachThreadInput(myTid, fgTid, FALSE);
    }
    SetTimer(m_overlayHwnd, kTimerCaretBlink, 530, nullptr);
    UpdateImeCompositionWindow();
    InstallOutsideClickHook();

    m_ctx->RequestFrame();
    return true;
}

namespace {
HWND g_launcherHookHwnd = nullptr;
bool g_launcherDraggingHook = false;
float g_launcherShadowPadPx = 24.0f;
} // namespace

LRESULT CALLBACK LauncherModule::OutsideMouseHookProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && g_launcherHookHwnd && !g_launcherDraggingHook &&
        (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN)) {
        const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
        RECT wr{};
        if (GetWindowRect(g_launcherHookHwnd, &wr)) {
            const LONG pad = static_cast<LONG>(std::lround(g_launcherShadowPadPx));
            RECT panelRc{ wr.left + pad, wr.top + pad, wr.right - pad, wr.bottom - pad };
            if (!PtInRect(&panelRc, ms->pt)) {
                PostMessageW(g_launcherHookHwnd, kMsgOutsideClickClose, 0, 0);
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

void LauncherModule::InstallOutsideClickHook() {
    RemoveOutsideClickHook();
    if (!m_overlayHwnd) return;
    g_launcherHookHwnd = m_overlayHwnd;
    g_launcherDraggingHook = false;
    g_launcherShadowPadPx = kShadowPad * m_dpiScale;
    m_outsideMouseHook = SetWindowsHookExW(WH_MOUSE_LL, &LauncherModule::OutsideMouseHookProc, GetModuleHandleW(nullptr), 0);
}

void LauncherModule::RemoveOutsideClickHook() {
    if (m_outsideMouseHook) {
        UnhookWindowsHookEx(m_outsideMouseHook);
        m_outsideMouseHook = nullptr;
    }
    if (g_launcherHookHwnd == m_overlayHwnd) {
        g_launcherHookHwnd = nullptr;
    }
}

void LauncherModule::DestroyPanelNow() {
    RemoveOutsideClickHook();
    DestroyDragGhost();
    if (m_draggingToDock && m_ctx) {
        m_ctx->NotifyDockExternalDragLeave();
    }
    m_draggingToDock = false;
    StopIconWorkers();
    m_lazyIcons.clear();
    m_requestedIcons.clear();
    m_results.clear();
    m_query.clear();
    m_imeCompStr.clear();
    m_queryAllSelected = false;
    m_clearSearchHovered = false;

    m_hintFmt.Reset();
    m_appNameFmt.Reset();
    m_inputFmt.Reset();
    ReleaseRenderResources();

    if (m_overlayHwnd) {
        KillTimer(m_overlayHwnd, kTimerPageDwell);
        KillTimer(m_overlayHwnd, kTimerDragEdgeFlip);
        KillTimer(m_overlayHwnd, kTimerCaretBlink);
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
    {
        std::lock_guard<std::mutex> lock(m_iconMtx);
        m_stopWorkers.store(true, std::memory_order_release);
    }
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
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.68f), &m_shadowTxtBrush);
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

bool LauncherModule::UpdateLiveGlassBackground() {
    if (!m_d2dContext || !m_ctx || m_widthPx <= 0 || m_heightPx <= 0) {
        return false;
    }
    ID3D11Device* d3dDev = m_ctx->Graphics().D3DDevice();
    ID3D11DeviceContext* d3dCtx = m_ctx->Graphics().D3DContext();
    if (!d3dDev || !d3dCtx || !m_overlayHwnd) {
        return false;
    }
    if (!m_glassInited) {
        if (!m_glassEffect.Initialize(d3dDev)) {
            return false;
        }
        m_glassInited = true;
    }

    const UINT texW = static_cast<UINT>(m_widthPx);
    const UINT texH = static_cast<UINT>(m_heightPx);
    const float dpi = 96.0f * m_dpiScale;
    const GridLayout l = ComputeLayout();

    // 始终使用最终屏幕居中坐标 (m_baseX, m_baseY)，绝不产生背景错位！
    const RECT monRc = m_ctx->Graphics().WallpaperMonitorRect();
    const RECT panelScreen{ m_baseX, m_baseY, m_baseX + static_cast<LONG>(texW), m_baseY + static_cast<LONG>(texH) };
    m_backdropCapture.Update(
        d3dDev, d3dCtx,
        m_ctx->Graphics().RawWallpaperTexture(),
        monRc, panelScreen,
        texW, texH);
    if (!m_backdropCapture.RawBackdropSRV()) {
        return false;
    }

    // 复用常驻 GPU 纹理（避免每帧重新分配）
    if (!m_gpuOutTex || !m_gpuOutRTV || !m_gpuBlurTex || !m_gpuBlurSRV || !m_gpuBlurRTV) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = texW;
        td.Height = texH;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (FAILED(d3dDev->CreateTexture2D(&td, nullptr, &m_gpuBlurTex)) ||
            FAILED(d3dDev->CreateShaderResourceView(m_gpuBlurTex.Get(), nullptr, &m_gpuBlurSRV)) ||
            FAILED(d3dDev->CreateRenderTargetView(m_gpuBlurTex.Get(), nullptr, &m_gpuBlurRTV)) ||
            FAILED(d3dDev->CreateTexture2D(&td, nullptr, &m_gpuOutTex)) ||
            FAILED(d3dDev->CreateRenderTargetView(m_gpuOutTex.Get(), nullptr, &m_gpuOutRTV))) {
            return false;
        }
        Microsoft::WRL::ComPtr<IDXGISurface> dxgiSurf;
        D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            dpi, dpi);
        if (FAILED(m_gpuOutTex.As(&dxgiSurf)) ||
            FAILED(m_d2dContext->CreateBitmapFromDxgiSurface(dxgiSurf.Get(), &bp, &m_cachedGlassBg))) {
            return false;
        }
    }

    const ThemePalette pal = m_ctx->CurrentThemePalette();
    // 磨砂模式采用 3 级 Dual-Kawase 柔和背景，Clear Glass 模式采用 1 级清透微柔底图
    if (pal.isClearGlass) {
        m_glassEffect.RunLightLiquidBlur(d3dCtx, m_backdropCapture.RawBackdropSRV(), m_gpuBlurRTV.Get(), texW, texH);
    } else {
        m_glassEffect.RunDualKawaseBlur(d3dCtx, m_backdropCapture.RawBackdropSRV(), m_gpuBlurRTV.Get(), texW, texH);
    }

    // 1) 主面板底板（与底栏主题色板实时同步）
    GlassPanelParams gp{};
    gp.centerX = ((l.panelRect.left + l.panelRect.right) * 0.5f) * m_dpiScale;
    gp.centerY = ((l.panelRect.top + l.panelRect.bottom) * 0.5f) * m_dpiScale;
    gp.halfW = ((l.panelRect.right - l.panelRect.left) * 0.5f) * m_dpiScale;
    gp.halfH = ((l.panelRect.bottom - l.panelRect.top) * 0.5f) * m_dpiScale;
    gp.cornerRadius = kCornerRadius * m_dpiScale;
    gp.refractionHeight = pal.isClearGlass ? 36.0f : 14.0f;
    gp.refractionAmount = pal.isClearGlass ? 38.0f : 8.0f;
    gp.depthEffect = pal.isClearGlass ? 0.36f : 0.08f;
    gp.dispersion = pal.isClearGlass ? 0.95f : 0.0f;
    gp.saturation = pal.isClearGlass ? 1.24f : 1.04f;
    gp.frostMix = pal.frostMix;
    gp.specularIntensity = pal.isClearGlass ? 1.15f : 0.42f;
    gp.tintR = pal.surfaceFill.r;
    gp.tintG = pal.surfaceFill.g;
    gp.tintB = pal.surfaceFill.b;
    gp.tintA = pal.surfaceFill.a;
    gp.dpiScale = m_dpiScale;
    gp.opacity = 1.0f;
    gp.highlightAngle = 0.785398f;
    gp.additiveOverExisting = false;

    if (!m_glassEffect.RenderGlassPanel(
            d3dCtx, m_backdropCapture.RawBackdropSRV(), m_gpuBlurSRV.Get(),
            m_gpuOutRTV.Get(), texW, texH, gp)) {
        return false;
    }

    // 2) 顶部搜索胶囊（内嵌深海暗底液态玻璃，浅色天空壁纸下白字高对比度）
    const float srRad = (l.searchRect.bottom - l.searchRect.top) * 0.5f;
    GlassPanelParams sp = gp;
    sp.centerX = ((l.searchRect.left + l.searchRect.right) * 0.5f) * m_dpiScale;
    sp.centerY = ((l.searchRect.top + l.searchRect.bottom) * 0.5f) * m_dpiScale;
    sp.halfW = ((l.searchRect.right - l.searchRect.left) * 0.5f) * m_dpiScale;
    sp.halfH = ((l.searchRect.bottom - l.searchRect.top) * 0.5f) * m_dpiScale;
    sp.cornerRadius = srRad * m_dpiScale;
    sp.refractionHeight = 18.0f;
    sp.refractionAmount = 24.0f;
    sp.depthEffect = 0.42f;
    sp.dispersion = 0.85f;
    sp.frostMix = 0.20f;
    sp.specularIntensity = 1.20f;
    sp.tintR = 0.04f; sp.tintG = 0.09f; sp.tintB = 0.16f; sp.tintA = 0.32f;
    sp.highlightAngle = -1.0f;
    sp.additiveOverExisting = true;
    m_glassEffect.RenderGlassPanel(
        d3dCtx, m_backdropCapture.RawBackdropSRV(), m_gpuBlurSRV.Get(),
        m_gpuOutRTV.Get(), texW, texH, sp);

    // 3) 右上角关闭按钮液态玻璃胶囊
    GlassPanelParams cp = sp;
    cp.centerX = ((l.closeBtnRect.left + l.closeBtnRect.right) * 0.5f) * m_dpiScale;
    cp.centerY = ((l.closeBtnRect.top + l.closeBtnRect.bottom) * 0.5f) * m_dpiScale;
    cp.halfW = ((l.closeBtnRect.right - l.closeBtnRect.left) * 0.5f) * m_dpiScale;
    cp.halfH = ((l.closeBtnRect.bottom - l.closeBtnRect.top) * 0.5f) * m_dpiScale;
    cp.cornerRadius = 10.0f * m_dpiScale;
    cp.refractionHeight = 11.0f;
    cp.refractionAmount = 15.0f;
    cp.tintA = 0.28f;
    m_glassEffect.RenderGlassPanel(
        d3dCtx, m_backdropCapture.RawBackdropSRV(), m_gpuBlurSRV.Get(),
        m_gpuOutRTV.Get(), texW, texH, cp);

    // 4) 底部分页胶囊轨道（与 DrawLaunchpad 中 slotW=28 像素级对齐，深海暗底提升页码清晰度）
    const int pc = PageCount();
    if (pc > 1) {
        const float slotW = 28.0f;
        const float railW = static_cast<float>(pc) * slotW + 8.0f;
        const float railH = 26.0f;
        const float railL = l.panelRect.left + (kPanelW - railW) * 0.5f;
        const float railT = l.dotsY - railH * 0.5f;
        GlassPanelParams rp = sp;
        rp.centerX = (railL + railW * 0.5f) * m_dpiScale;
        rp.centerY = (railT + railH * 0.5f) * m_dpiScale;
        rp.halfW = (railW * 0.5f) * m_dpiScale;
        rp.halfH = (railH * 0.5f) * m_dpiScale;
        rp.cornerRadius = (railH * 0.5f) * m_dpiScale;
        rp.refractionHeight = 12.0f;
        rp.refractionAmount = 18.0f;
        rp.tintA = 0.34f;
        m_glassEffect.RenderGlassPanel(
            d3dCtx, m_backdropCapture.RawBackdropSRV(), m_gpuBlurSRV.Get(),
            m_gpuOutRTV.Get(), texW, texH, rp);
    }

    m_lastBackdropRefreshMs = GetTickCount64();
    return m_cachedGlassBg != nullptr;
}

void LauncherModule::BakeStaticGlassBackground() {
    m_cachedGlassBg.Reset();
    m_gpuBlurTex.Reset();
    m_gpuBlurSRV.Reset();
    m_gpuBlurRTV.Reset();
    m_gpuOutTex.Reset();
    m_gpuOutRTV.Reset();
    if (!m_d2dContext || !m_ctx || m_widthPx <= 0 || m_heightPx <= 0) {
        return;
    }
    if (UpdateLiveGlassBackground()) {
        return;
    }
    const UINT texW = static_cast<UINT>(m_widthPx);
    const UINT texH = static_cast<UINT>(m_heightPx);
    const float dpi = 96.0f * m_dpiScale;
    GridLayout l = ComputeLayout();

    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi,
        dpi);
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> bg;
    if (FAILED(m_d2dContext->CreateBitmap(D2D1::SizeU(texW, texH),
                                          nullptr, 0, &props, &bg))) {
        return;
    }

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

    // 2. 复刻 v7 liquid 晶莹高透液态玻璃主体（清透壁纸采样 + 轻烟熏晶体底 + 对角微光 + 1.25px 晶体亮边）
    {
        using Microsoft::WRL::ComPtr;
        const D2D1_ROUNDED_RECT panelRR = D2D1::RoundedRect(l.panelRect, kCornerRadius, kCornerRadius);

        // 真圆角裁切：壁纸采样 + 晶体渐变 + 弯月面折射高光
        ComPtr<ID2D1RoundedRectangleGeometry> clipGeo;
        ComPtr<ID2D1Layer> clipLayer;
        bool layerOn = false;
        if (SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreateRoundedRectangleGeometry(panelRR, &clipGeo)) &&
            SUCCEEDED(m_d2dContext->CreateLayer(&clipLayer))) {
            m_d2dContext->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), clipGeo.Get()), clipLayer.Get());
            layerOn = true;
        }

        // 1:1 屏幕坐标采样高清轻模糊壁纸（让桌面底图色彩透亮呈现）
        ID2D1Bitmap1* wp = m_ctx->Graphics().SharpWallpaper()
            ? m_ctx->Graphics().SharpWallpaper()
            : m_ctx->Graphics().BlurredWallpaper();
        const RECT monRc = m_ctx->Graphics().WallpaperMonitorRect();
        const float monW = static_cast<float>(std::max(1L, monRc.right - monRc.left));
        const float monH = static_cast<float>(std::max(1L, monRc.bottom - monRc.top));
        RECT wr{};
        if (wp && monW > 1.0f && monH > 1.0f && m_overlayHwnd && GetWindowRect(m_overlayHwnd, &wr)) {
            const D2D1_SIZE_F bsz = wp->GetSize();
            const float screenL = static_cast<float>(wr.left) + l.panelRect.left * m_dpiScale;
            const float screenT = static_cast<float>(wr.top) + l.panelRect.top * m_dpiScale;
            const float screenR = static_cast<float>(wr.left) + l.panelRect.right * m_dpiScale;
            const float screenB = static_cast<float>(wr.top) + l.panelRect.bottom * m_dpiScale;
            const float u0 = std::clamp((screenL - static_cast<float>(monRc.left)) / monW, 0.0f, 1.0f);
            const float v0 = std::clamp((screenT - static_cast<float>(monRc.top)) / monH, 0.0f, 1.0f);
            const float u1 = std::clamp((screenR - static_cast<float>(monRc.left)) / monW, 0.0f, 1.0f);
            const float v1 = std::clamp((screenB - static_cast<float>(monRc.top)) / monH, 0.0f, 1.0f);
            if (u1 > u0 && v1 > v0) {
                m_d2dContext->DrawBitmap(
                    wp, l.panelRect, 0.94f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
                    D2D1::RectF(u0 * bsz.width, v0 * bsz.height, u1 * bsz.width, v1 * bsz.height));
            }
        }

        // 轻盈通透深海烟熏晶体底（0.22 压暗，保证白字图标锐利清晰同时不发灰）
        ComPtr<ID2D1SolidColorBrush> veilBr;
        if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(10.0f / 255.0f, 18.0f / 255.0f, 32.0f / 255.0f, 0.24f), &veilBr))) {
            m_d2dContext->FillRoundedRectangle(panelRR, veilBr.Get());
        }

        // 对角晶体微光渐变填充：左上 16% -> 中部 3% -> 右下 10%
        D2D1_GRADIENT_STOP baseStops[3]{
            { 0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f) },
            { 0.50f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.03f) },
            { 1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f) }
        };
        ComPtr<ID2D1GradientStopCollection> baseCol;
        if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(baseStops, 3, &baseCol))) {
            ComPtr<ID2D1LinearGradientBrush> baseBr;
            if (SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(l.panelRect.left, l.panelRect.top),
                        D2D1::Point2F(l.panelRect.right, l.panelRect.bottom)),
                    baseCol.Get(), &baseBr))) {
                m_d2dContext->FillRoundedRectangle(panelRR, baseBr.Get());
            }
        }

        // 顶部液态弯月面主受光折射高光（18 DIP 柔和衰减）
        {
            D2D1_GRADIENT_STOP topStops[3]{
                { 0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.46f) },
                { 0.22f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f) },
                { 1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f) }
            };
            ComPtr<ID2D1GradientStopCollection> col;
            if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(topStops, 3, &col))) {
                const D2D1_RECT_F band = D2D1::RectF(l.panelRect.left, l.panelRect.top, l.panelRect.right, l.panelRect.top + 18.0f);
                ComPtr<ID2D1LinearGradientBrush> br;
                if (SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(band.left, band.top), D2D1::Point2F(band.left, band.bottom)),
                        col.Get(), &br))) {
                    m_d2dContext->FillRectangle(band, br.Get());
                }
            }
        }

        // 底部柔和反光（0 -> 0.18）
        {
            D2D1_GRADIENT_STOP botStops[2]{
                { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f) },
                { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f) }
            };
            ComPtr<ID2D1GradientStopCollection> col;
            if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(botStops, 2, &col))) {
                const D2D1_RECT_F band = D2D1::RectF(l.panelRect.left, l.panelRect.bottom - 7.0f, l.panelRect.right, l.panelRect.bottom);
                ComPtr<ID2D1LinearGradientBrush> br;
                if (SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(band.left, band.top), D2D1::Point2F(band.left, band.bottom)),
                        col.Get(), &br))) {
                    m_d2dContext->FillRectangle(band, br.Get());
                }
            }
        }

        if (layerOn) {
            m_d2dContext->PopLayer();
        }

        // 极细外压边 + 标志性 1.25px 对角晶体高光描边（左上 0.68 -> 边 0.24 -> 右下 0.46）
        ComPtr<ID2D1SolidColorBrush> darkRim;
        if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.22f), &darkRim))) {
            m_d2dContext->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(l.panelRect.left + 0.35f, l.panelRect.top + 0.35f,
                                              l.panelRect.right - 0.35f, l.panelRect.bottom - 0.35f),
                                  kCornerRadius - 0.35f, kCornerRadius - 0.35f),
                darkRim.Get(), 0.7f);
        }
        D2D1_GRADIENT_STOP rimStops[4]{
            { 0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.68f) },
            { 0.35f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f) },
            { 0.72f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f) },
            { 1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.46f) }
        };
        ComPtr<ID2D1GradientStopCollection> rimCol;
        if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(rimStops, 4, &rimCol))) {
            ComPtr<ID2D1LinearGradientBrush> rimBr;
            if (SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(l.panelRect.left, l.panelRect.top),
                        D2D1::Point2F(l.panelRect.right, l.panelRect.bottom)),
                    rimCol.Get(), &rimBr))) {
                const D2D1_ROUNDED_RECT er = D2D1::RoundedRect(
                    D2D1::RectF(l.panelRect.left + 0.85f, l.panelRect.top + 0.85f,
                                l.panelRect.right - 0.85f, l.panelRect.bottom - 0.85f),
                    kCornerRadius - 0.85f, kCornerRadius - 0.85f);
                m_d2dContext->DrawRoundedRectangle(er, rimBr.Get(), 1.25f);
            }
        }
    }

    // 3. 顶部晶莹液态玻璃搜索框与放大镜图标（复刻 v7 liquid 搜索胶囊）
    const float srRadius = (l.searchRect.bottom - l.searchRect.top) * 0.5f;
    {
        using Microsoft::WRL::ComPtr;
        ComPtr<ID2D1SolidColorBrush> searchBg;
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f), &searchBg);
        if (searchBg) {
            m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(l.searchRect, srRadius, srRadius), searchBg.Get());
        }
        D2D1_GRADIENT_STOP sRimStops[3]{
            { 0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.64f) },
            { 0.50f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f) },
            { 1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.44f) }
        };
        ComPtr<ID2D1GradientStopCollection> sRimCol;
        if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(sRimStops, 3, &sRimCol))) {
            ComPtr<ID2D1LinearGradientBrush> sRimBr;
            if (SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(l.searchRect.left, l.searchRect.top),
                        D2D1::Point2F(l.searchRect.right, l.searchRect.bottom)),
                    sRimCol.Get(), &sRimBr))) {
                m_d2dContext->DrawRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(l.searchRect.left + 0.6f, l.searchRect.top + 0.6f,
                                                  l.searchRect.right - 0.6f, l.searchRect.bottom - 0.6f),
                                      srRadius - 0.6f, srRadius - 0.6f),
                    sRimBr.Get(), 1.1f);
            }
        }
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
    m_backdropCapture.Shutdown();
    m_glassEffect.Shutdown();
    m_glassInited = false;
    m_gpuOutRTV.Reset();
    m_gpuOutTex.Reset();
    m_gpuBlurRTV.Reset();
    m_gpuBlurSRV.Reset();
    m_gpuBlurTex.Reset();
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
    const float padX = 24.0f;
    const float searchH = 38.0f;
    l.searchRect = D2D1::RectF(
        l.panelRect.left + padX,
        l.panelRect.top + 20.0f,
        l.panelRect.right - 56.0f,
        l.panelRect.top + 20.0f + searchH);
    l.clearSearchRect = D2D1::RectF(
        l.searchRect.right - 30.0f,
        l.searchRect.top + 7.0f,
        l.searchRect.right - 6.0f,
        l.searchRect.bottom - 7.0f);
    l.closeBtnRect = D2D1::RectF(
        l.panelRect.right - 46.0f,
        l.panelRect.top + 24.0f,
        l.panelRect.right - 18.0f,
        l.panelRect.top + 52.0f);

    l.cellW = (kPanelW - padX * 2.0f) / static_cast<float>(kGridCols);
    l.cellH = 102.0f;
    l.iconSize = 46.0f;
    l.gridLeft = l.panelRect.left + padX;
    l.gridTop = l.searchRect.bottom + 14.0f;
    l.dotsY = l.gridTop + l.cellH * static_cast<float>(kGridRows) + 12.0f;

    // 下部双列快捷控制区（2 列 x 3 行）
    const float ctrlTop = l.dotsY + 24.0f;
    const float colGap = 12.0f;
    const float rowGap = 8.0f;
    const float colW = (kPanelW - padX * 2.0f - colGap) * 0.5f;
    const float rowH = 36.0f;
    for (int i = 0; i < 6; ++i) {
        const int col = i % 2;
        const int row = i / 2;
        const float x = l.panelRect.left + padX + static_cast<float>(col) * (colW + colGap);
        const float y = ctrlTop + static_cast<float>(row) * (rowH + rowGap);
        l.toggleRects[i] = D2D1::RectF(x, y, x + colW, y + rowH);
    }

    // 5 色主题圆点条（Frost / Deep Teal / Obsidian / Sand / Clear）
    const float swatchY = ctrlTop + 3.0f * (rowH + rowGap) + 6.0f;
    const float swatchR = 11.0f;
    float sx = l.panelRect.left + padX + 54.0f;
    for (int i = 0; i < 5; ++i) {
        l.themeSwatchRects[i] = D2D1::RectF(sx - swatchR, swatchY - swatchR, sx + swatchR, swatchY + swatchR);
        sx += 32.0f;
    }

    // 底部用户信息与快捷动作条
    const float footTop = l.panelRect.bottom - 44.0f;
    l.footerRect = D2D1::RectF(l.panelRect.left + padX, footTop, l.panelRect.right - padX, l.panelRect.bottom - 8.0f);
    l.footerNativeStartRect = D2D1::RectF(l.footerRect.right - 98.0f, footTop + 4.0f, l.footerRect.right, footTop + 30.0f);
    l.footerLockRect        = D2D1::RectF(l.footerNativeStartRect.left - 62.0f, footTop + 4.0f, l.footerNativeStartRect.left - 8.0f, footTop + 30.0f);
    l.footerSettingsRect    = D2D1::RectF(l.footerLockRect.left - 78.0f, footTop + 4.0f, l.footerLockRect.left - 8.0f, footTop + 30.0f);
    return l;
}

int LauncherModule::PageCount() const {
    // 搜索态统一切为单页展示，清空后还原完整分页视图
    if (!m_query.empty() || m_results.empty()) {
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
    if (!m_results.empty()) {
        m_selectedIndex = std::clamp(m_currentPage * kAppsPerPage, 0, static_cast<int>(m_results.size()) - 1);
    }
    m_dirty = true;
    PrioritizePageIcons(m_currentPage);
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

void LauncherModule::ApplyCustomOrder() {
    if (!m_ctx || m_results.empty()) {
        return;
    }
    const auto& order = m_ctx->ConfigMgr().Config().launcherOrder;
    if (order.empty()) {
        return;
    }
    // launchPath → 名次；未出现在自定义顺序里的应用保持原有搜索顺序排在后面
    std::unordered_map<std::wstring, size_t> rank;
    rank.reserve(order.size());
    for (size_t i = 0; i < order.size(); ++i) {
        rank[ConfigManager::Utf8ToWide(order[i])] = i;
    }
    std::stable_sort(m_results.begin(), m_results.end(),
        [&rank](const IndexedApp& a, const IndexedApp& b) {
            const auto ia = rank.find(a.launchPath);
            const auto ib = rank.find(b.launchPath);
            if (ia == rank.end() && ib == rank.end()) {
                return false;
            }
            if (ia == rank.end()) {
                return false;
            }
            if (ib == rank.end()) {
                return true;
            }
            return ia->second < ib->second;
        });
}

void LauncherModule::CommitLauncherOrder() {
    if (!m_ctx || m_results.empty()) {
        return;
    }
    // 拖动过程中 m_results 已经实时重排好了，这里只负责把最终顺序落盘一次
    auto& order = m_ctx->ConfigMgr().Config().launcherOrder;
    order.clear();
    order.reserve(m_results.size());
    for (const auto& app : m_results) {
        order.push_back(ConfigManager::WideToUtf8(app.launchPath));
    }
    m_ctx->ConfigMgr().Save();
    PrioritizePageIcons(m_currentPage);
    m_dirty = true;
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

void LauncherModule::UpdateSearchResults() {
    m_calcResult.clear();
    m_webSearchLabel.clear();
    if (!m_query.empty()) {
        AppIndex::TryEvaluateExpression(m_query, m_calcResult);
        if (m_query.size() > 2 && m_query[1] == L' ' && (m_query[0] == L'g' || m_query[0] == L'G')) {
            m_webSearchLabel = L"Google 搜索：" + m_query.substr(2) + L"  ·  回车在浏览器打开";
        } else if (m_query.size() > 2 && m_query[1] == L' ' && (m_query[0] == L'b' || m_query[0] == L'B')) {
            m_webSearchLabel = L"必应搜索：" + m_query.substr(2) + L"  ·  回车在浏览器打开";
        } else if (m_query.size() > 3 && m_query[2] == L' ' &&
                   ((m_query[0] == L'g' || m_query[0] == L'G') && (m_query[1] == L'h' || m_query[1] == L'H'))) {
            m_webSearchLabel = L"GitHub 搜索：" + m_query.substr(3) + L"  ·  回车在浏览器打开";
        }
    }

    const size_t limit = m_query.empty() ? 360 : static_cast<size_t>(kAppsPerPage);
    m_results = m_index.Search(m_query, limit);
    // 仅在未搜索时套用用户自定义排序，搜索结果严格按拼音/前缀/频次得分排序
    if (m_query.empty()) {
        ApplyCustomOrder();
    }
    m_currentPage = 0;
    m_pageOffset.Snap(0.0f);
    m_pagePillX.Snap(0.0f);
    m_hoveredPageDot = -1;
    m_dwellPendingPage = -1;
    m_selectedIndex = m_results.empty() ? -1 : 0;
    m_hoveredIndex = -1;
    m_iconVisualPos.clear();
    m_orderDirtyOnSettle = false;
    m_caretVisible = true;
    m_dirty = true;
    PrioritizePageIcons(0);
    UpdateImeCompositionWindow();
}

void LauncherModule::ClearSearchQuery() {
    m_query.clear();
    m_imeCompStr.clear();
    m_queryAllSelected = false;
    UpdateSearchResults();
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

void LauncherModule::PasteClipboardIntoQuery() {
    if (!OpenClipboard(m_overlayHwnd)) {
        return;
    }
    HANDLE hData = GetClipboardData(CF_UNICODETEXT);
    if (hData) {
        if (const wchar_t* raw = static_cast<const wchar_t*>(GlobalLock(hData))) {
            if (m_queryAllSelected) {
                m_query.clear();
                m_queryAllSelected = false;
            }
            for (const wchar_t* p = raw; *p != L'\0' && m_query.size() < 64; ++p) {
                if (*p >= 0x20 && *p != L'\r' && *p != L'\n' && *p != L'\t') {
                    m_query.push_back(*p);
                }
            }
            GlobalUnlock(hData);
            UpdateSearchResults();
            if (m_ctx) {
                m_ctx->RequestFrame();
            }
        }
    }
    CloseClipboard();
}

float LauncherModule::MeasureTextWidthDip(const std::wstring& text) const {
    if (text.empty() || !m_ctx || !m_inputFmt) {
        return 0.0f;
    }
    IDWriteFactory* dw = m_ctx->Graphics().DWriteFactory();
    if (!dw) {
        return 0.0f;
    }
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dw->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()),
                                    m_inputFmt.Get(), 260.0f, 38.0f, &layout)) || !layout) {
        return 0.0f;
    }
    DWRITE_TEXT_METRICS metrics{};
    if (SUCCEEDED(layout->GetMetrics(&metrics))) {
        return metrics.widthIncludingTrailingWhitespace;
    }
    return 0.0f;
}

void LauncherModule::UpdateImeCompositionWindow() {
    if (!m_overlayHwnd) {
        return;
    }
    HIMC hImc = ImmGetContext(m_overlayHwnd);
    if (!hImc) {
        return;
    }
    const GridLayout l = ComputeLayout();
    const float textW = MeasureTextWidthDip(m_query + m_imeCompStr);
    const float caretDipX = std::min(l.searchRect.left + 36.0f + textW, l.clearSearchRect.left - 4.0f);
    const float caretDipY = l.searchRect.bottom + 2.0f;
    COMPOSITIONFORM cf{};
    cf.dwStyle = CFS_POINT;
    cf.ptCurrentPos.x = static_cast<LONG>(std::lround(caretDipX * m_dpiScale));
    cf.ptCurrentPos.y = static_cast<LONG>(std::lround(caretDipY * m_dpiScale));
    ImmSetCompositionWindow(hImc, &cf);
    CANDIDATEFORM cand{};
    cand.dwIndex = 0;
    cand.dwStyle = CFS_CANDIDATEPOS;
    cand.ptCurrentPos = cf.ptCurrentPos;
    ImmSetCandidateWindow(hImc, &cand);
    ImmReleaseContext(m_overlayHwnd, hImc);
}

void LauncherModule::DestroyDragGhost() {
    if (m_ghostD2d) {
        m_ghostD2d->SetTarget(nullptr);
    }
    m_ghostTargetBmp.Reset();
    m_ghostDcompVisual.Reset();
    m_ghostDcompTarget.Reset();
    m_ghostSwapChain.Reset();
    m_ghostD2d.Reset();
    if (m_dragGhostHwnd) {
        DestroyWindow(m_dragGhostHwnd);
        m_dragGhostHwnd = nullptr;
    }
}

void LauncherModule::ShowDragGhost(const std::wstring& launchPath, POINT screenPt) {
    if (!m_ctx) return;
    if (m_dragGhostHwnd) {
        MoveDragGhost(screenPt);
        return;
    }
    const int szPx = std::max(1, static_cast<int>(std::lround(72.0f * m_dpiScale)));
    HINSTANCE hInst = m_ctx->Instance();
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = hInst;
    wc.lpszClassName = L"LiquidGlassDragGhost";
    RegisterClassExW(&wc);

    m_dragGhostHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        L"LiquidGlassDragGhost", L"", WS_POPUP,
        screenPt.x - szPx / 2, screenPt.y - szPx / 2, szPx, szPx,
        nullptr, nullptr, hInst, nullptr);
    if (!m_dragGhostHwnd) return;

    auto& g = m_ctx->Graphics();
    Microsoft::WRL::ComPtr<IDXGISurface> surf;
    if (!g.CreateD2DDeviceContext(m_ghostD2d) ||
        !g.CreateSwapChainForComposition(static_cast<UINT>(szPx), static_cast<UINT>(szPx), m_ghostSwapChain) ||
        FAILED(m_ghostSwapChain->GetBuffer(0, IID_PPV_ARGS(&surf)))) {
        DestroyDragGhost();
        return;
    }
    const float dpi = 96.0f * m_dpiScale;
    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi, dpi);
    if (FAILED(m_ghostD2d->CreateBitmapFromDxgiSurface(surf.Get(), &props, &m_ghostTargetBmp))) {
        DestroyDragGhost();
        return;
    }
    m_ghostD2d->SetDpi(dpi, dpi);
    auto iconBmp = m_ctx->Icons().GetIconBitmap(
        m_ghostD2d.Get(), g.WICFactory(), launchPath, launchPath, 0, 96);
    m_ghostD2d->SetTarget(m_ghostTargetBmp.Get());

    m_ghostD2d->BeginDraw();
    m_ghostD2d->SetTransform(D2D1::Matrix3x2F::Identity());
    m_ghostD2d->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> shBr;
    if (SUCCEEDED(m_ghostD2d->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.30f), &shBr))) {
        m_ghostD2d->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(10.0f, 14.0f, 62.0f, 66.0f), 14.0f, 14.0f), shBr.Get());
    }
    if (iconBmp) {
        m_ghostD2d->DrawBitmap(iconBmp.Get(), D2D1::RectF(8.0f, 8.0f, 64.0f, 64.0f), 0.94f, D2D1_INTERPOLATION_MODE_LINEAR);
    }
    if (SUCCEEDED(m_ghostD2d->EndDraw())) {
        m_ghostSwapChain->Present(0, 0);
        if (IDCompositionDesktopDevice* dcomp = g.DCompDevice()) {
            if (SUCCEEDED(dcomp->CreateTargetForHwnd(m_dragGhostHwnd, TRUE, &m_ghostDcompTarget)) &&
                SUCCEEDED(dcomp->CreateVisual(&m_ghostDcompVisual))) {
                m_ghostDcompVisual->SetContent(m_ghostSwapChain.Get());
                m_ghostDcompTarget->SetRoot(m_ghostDcompVisual.Get());
                dcomp->Commit();
            }
        }
    }
    ShowWindow(m_dragGhostHwnd, SW_SHOWNOACTIVATE);
}

void LauncherModule::MoveDragGhost(POINT screenPt) {
    if (!m_dragGhostHwnd) return;
    const int szPx = std::max(1, static_cast<int>(std::lround(72.0f * m_dpiScale)));
    SetWindowPos(m_dragGhostHwnd, HWND_TOPMOST,
                 screenPt.x - szPx / 2, screenPt.y - szPx / 2, 0, 0,
                 SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

bool LauncherModule::TryExecuteSpecialQuery() {
    if (!m_calcResult.empty()) {
        if (OpenClipboard(m_overlayHwnd)) {
            EmptyClipboard();
            const size_t bytes = (m_calcResult.size() + 1) * sizeof(wchar_t);
            HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
            if (hMem) {
                if (void* dst = GlobalLock(hMem)) {
                    std::memcpy(dst, m_calcResult.c_str(), bytes);
                    GlobalUnlock(hMem);
                    SetClipboardData(CF_UNICODETEXT, hMem);
                } else {
                    GlobalFree(hMem);
                }
            }
            CloseClipboard();
        }
        CloseAnimated();
        return true;
    }

    if (!m_webSearchLabel.empty()) {
        auto urlEncodeUtf8 = [](const std::wstring& ws) -> std::wstring {
            const std::string utf8 = ConfigManager::WideToUtf8(ws);
            static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
            std::wstring out;
            for (unsigned char c : utf8) {
                if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
                    out.push_back(static_cast<wchar_t>(c));
                } else if (c == ' ') {
                    out.push_back(L'+');
                } else {
                    out.push_back(L'%');
                    out.push_back(kHex[c >> 4]);
                    out.push_back(kHex[c & 0x0F]);
                }
            }
            return out;
        };
        std::wstring url;
        if (m_query.size() > 2 && m_query[1] == L' ' && (m_query[0] == L'g' || m_query[0] == L'G')) {
            url = L"https://www.google.com/search?q=" + urlEncodeUtf8(m_query.substr(2));
        } else if (m_query.size() > 2 && m_query[1] == L' ' && (m_query[0] == L'b' || m_query[0] == L'B')) {
            url = L"https://www.bing.com/search?q=" + urlEncodeUtf8(m_query.substr(2));
        } else if (m_query.size() > 3 && m_query[2] == L' ') {
            url = L"https://github.com/search?q=" + urlEncodeUtf8(m_query.substr(3));
        }
        if (!url.empty()) {
            DestroyPanelNow();
            WorkerPool::Instance().Post([u = std::move(url)]() {
                ShellExecuteW(nullptr, L"open", u.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            });
            return true;
        }
    }
    return false;
}

void LauncherModule::ShowAppContextMenu(int index, POINT screenPt) {
    if (!m_ctx || !m_overlayHwnd || index < 0 || static_cast<size_t>(index) >= m_results.size()) return;
    const IndexedApp app = m_results[static_cast<size_t>(index)];
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, 5101, L"打开");
    if (!app.isCommand && !app.isUwp) {
        AppendMenuW(menu, MF_STRING, 5102, L"以管理员身份运行");
        AppendMenuW(menu, MF_STRING, 5103, L"打开文件所在位置");
    }
    if (!app.isCommand) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, 5104, L"固定到 Dock");
    }
    SetForegroundWindow(m_overlayHwnd);
    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screenPt.x, screenPt.y, m_overlayHwnd, nullptr);
    PostMessageW(m_overlayHwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);

    if (cmd == 5101) {
        LaunchIndex(index);
    } else if (cmd == 5102) {
        DestroyPanelNow();
        WorkerPool::Instance().Post([p = app.launchPath]() {
            ShellExecuteW(nullptr, L"runas", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        });
    } else if (cmd == 5103) {
        DestroyPanelNow();
        std::wstring arg = L"/select,\"" + app.launchPath + L"\"";
        WorkerPool::Instance().Post([a = std::move(arg)]() {
            ShellExecuteW(nullptr, L"open", L"explorer.exe", a.c_str(), nullptr, SW_SHOWNORMAL);
        });
    } else if (cmd == 5104 && m_ctx) {
        auto& pinned = m_ctx->ConfigMgr().Config().pinnedApps;
        std::wstring targetPath = app.isUwp && !app.aumid.empty() ? (L"shell:AppsFolder\\" + app.aumid) : app.launchPath;
        DockAppItem item;
        item.name = app.name;
        item.path = targetPath;
        if (!app.isUwp) {
            ResolvedAppInfo info{};
            if (IconCache::ResolveDroppedFile(app.launchPath, info)) {
                item.path = info.targetPath;
                item.args = info.args;
                item.iconPath = info.iconPath;
                item.iconIndex = info.iconIndex;
            }
        }
        bool dup = false;
        for (const auto& existing : pinned) {
            if (_wcsicmp(existing.path.c_str(), item.path.c_str()) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            pinned.push_back(std::move(item));
            m_ctx->ConfigMgr().Save();
            m_ctx->NotifyDisplayGeometryChanged();
        }
        CloseAnimated();
    }
}

void LauncherModule::LaunchIndex(int index) {
    if (index < 0 || static_cast<size_t>(index) >= m_results.size()) {
        return;
    }
    const IndexedApp app = m_results[static_cast<size_t>(index)];
    m_index.RecordLaunch(app.launchPath);

    if (app.isCommand && app.launchPath.rfind(L"vellum:cmd:", 0) == 0) {
        const std::wstring cmd = app.launchPath.substr(11);
        AppContext* ctx = m_ctx;
        DestroyPanelNow();
        if (cmd == L"control_center" && ctx) { ctx->ToggleControlCenter(); return; }
        if (cmd == L"settings" && ctx) { ctx->ToggleSettings(); return; }
        if (cmd == L"lock") { LockWorkStation(); return; }
        WorkerPool::Instance().Post([cmd]() {
            if (cmd == L"win_settings") {
                ShellExecuteW(nullptr, L"open", L"ms-settings:", nullptr, nullptr, SW_SHOWNORMAL);
            } else if (cmd == L"taskmgr") {
                ShellExecuteW(nullptr, L"open", L"taskmgr.exe", nullptr, nullptr, SW_SHOWNORMAL);
            } else if (cmd == L"terminal") {
                if (reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", L"wt.exe", nullptr, nullptr, SW_SHOWNORMAL)) <= 32) {
                    ShellExecuteW(nullptr, L"open", L"powershell.exe", nullptr, nullptr, SW_SHOWNORMAL);
                }
            } else if (cmd == L"recycle") {
                ShellExecuteW(nullptr, L"open", L"shell:RecycleBinFolder", nullptr, nullptr, SW_SHOWNORMAL);
            } else if (cmd == L"sleep") {
                ShellExecuteW(nullptr, L"open", L"rundll32.exe", L"powrprof.dll,SetSuspendState 0,1,0", nullptr, SW_HIDE);
            } else if (cmd == L"restart_explorer") {
                ShellExecuteW(nullptr, L"open", L"cmd.exe", L"/c taskkill /f /im explorer.exe & start explorer.exe", nullptr, SW_HIDE);
            } else if (cmd == L"reboot") {
                ShellExecuteW(nullptr, L"open", L"shutdown.exe", L"/r /t 0", nullptr, SW_HIDE);
            } else if (cmd == L"shutdown") {
                ShellExecuteW(nullptr, L"open", L"shutdown.exe", L"/s /t 0", nullptr, SW_HIDE);
            }
        });
        return;
    }

    DestroyPanelNow();

    const bool allowNcmCdp = WindowPreviewPopup::IsNcmCdpSyncEnabled();
    WorkerPool::Instance().Post([app, allowNcmCdp]() {
        HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        if (app.isUwp && !app.aumid.empty()) {
            Microsoft::WRL::ComPtr<IApplicationActivationManager> aam;
            if (SUCCEEDED(CoCreateInstance(CLSID_ApplicationActivationManager, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&aam))) && aam) {
                DWORD pid = 0;
                if (SUCCEEDED(aam->ActivateApplication(app.aumid.c_str(), nullptr, AO_NONE, &pid))) {
                    if (SUCCEEDED(hrCo)) CoUninitialize();
                    return;
                }
            }
        }
        std::wstring fileToOpen = app.launchPath;
        std::wstring args;
        if (allowNcmCdp) {
            ResolvedAppInfo info{};
            if (IconCache::ResolveDroppedFile(app.launchPath, info)) {
                std::wstring low = info.targetPath;
                for (wchar_t& c : low) if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
                if (low.find(L"cloudmusic.exe") != std::wstring::npos) {
                    fileToOpen = info.targetPath;
                    args = info.args;
                    if (args.find(L"remote-debugging-port") == std::wstring::npos) {
                        if (!args.empty()) args += L" ";
                        args += L"--remote-debugging-port=9222";
                    }
                }
            }
        }
        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.lpVerb = L"open";
        sei.lpFile = fileToOpen.c_str();
        sei.lpParameters = args.empty() ? nullptr : args.c_str();
        sei.nShow = SW_SHOWDEFAULT;
        ShellExecuteExW(&sei);
        if (SUCCEEDED(hrCo)) CoUninitialize();
    });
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

D2D1_POINT_2F LauncherModule::SlotCenterDip(const GridLayout& l, int idx, float pageOffset) const {
    const int page = idx / kAppsPerPage;
    const int local = idx % kAppsPerPage;
    const int row = local / kGridCols;
    const int col = local % kGridCols;
    const float offsetX = (static_cast<float>(page) - pageOffset) * kPanelW;
    const float cellX = l.gridLeft + static_cast<float>(col) * l.cellW + offsetX;
    const float cellY = l.gridTop + static_cast<float>(row) * l.cellH;
    return D2D1::Point2F(cellX + l.cellW * 0.5f, cellY + l.cellH * 0.38f);
}

int LauncherModule::HitTestAppCellHysteresis(float dipX, float dipY) const {
    if (m_results.empty()) {
        return -1;
    }
    GridLayout l = ComputeLayout();
    const float gridRight = l.gridLeft + l.cellW * static_cast<float>(kGridCols);
    const float gridBottom = l.gridTop + l.cellH * static_cast<float>(kGridRows);
    if (dipX < l.gridLeft || dipX >= gridRight || dipY < l.gridTop || dipY >= gridBottom) {
        return -1;
    }
    const float relX = dipX - l.gridLeft;
    const float relY = dipY - l.gridTop;
    const int col = static_cast<int>(relX / l.cellW);
    const int row = static_cast<int>(relY / l.cellH);
    if (col < 0 || col >= kGridCols || row < 0 || row >= kGridRows) {
        return -1;
    }
    // 15% 槽位迟滞区防抖：仅进入目标槽位中心 70% 核心区时才触发换位，避免边界反复横跳
    const float inCellX = relX - static_cast<float>(col) * l.cellW;
    const float inCellY = relY - static_cast<float>(row) * l.cellH;
    if (inCellX < l.cellW * 0.15f || inCellX > l.cellW * 0.85f ||
        inCellY < l.cellH * 0.15f || inCellY > l.cellH * 0.85f) {
        return -1;
    }
    const int idx = m_currentPage * kAppsPerPage + row * kGridCols + col;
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
    m_lastBackdropRefreshMs = 0;
    if (m_isOpen && m_overlayHwnd) {
        UpdateLiveGlassBackground();
        m_dirty = true;
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
    }
}

void LauncherModule::OnThemePresetChanged(const std::string&) {
    if (!m_ctx) return;
    OnThemeChanged(m_ctx->CurrentThemePalette().isLight);
}

void LauncherModule::OnDisplayChanged() {
    if (m_isOpen && m_overlayHwnd && m_ctx) {
        m_dpiScale = static_cast<float>(GetDpiForWindow(m_overlayHwnd)) / 96.0f;
        const float totalDipW = kPanelW + kShadowPad * 2.0f;
        const float totalDipH = kPanelH + kShadowPad * 2.0f;
        m_widthPx = static_cast<int>(std::ceil(totalDipW * m_dpiScale));
        m_heightPx = static_cast<int>(std::ceil(totalDipH * m_dpiScale));
        HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hMon, &mi)) {
            const int workW = mi.rcWork.right - mi.rcWork.left;
            m_baseX = mi.rcWork.left + (workW - m_widthPx) / 2;
            const int barLiftPx = static_cast<int>(std::lround(62.0f * m_dpiScale));
            m_baseY = std::max(static_cast<int>(mi.rcWork.top) + 12,
                               static_cast<int>(mi.rcMonitor.bottom) - m_heightPx - barLiftPx);
        }
        g_launcherShadowPadPx = kShadowPad * m_dpiScale;
        SyncWindowBounds();
        CreateRenderResources();
        m_ctx->ApplyCaptureAffinity(m_overlayHwnd);
        m_dirty = true;
        m_ctx->RequestFrame();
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

    // 帧率无关的指数平滑插值：所有非拖拽图标丝滑滑开让位，松手后拖拽图标平滑落位
    if (!m_results.empty()) {
        const GridLayout l = ComputeLayout();
        const float safeDt = std::clamp(dt, 0.001f, 0.05f);
        const float smoothAlpha = 1.0f - std::exp(-18.0f * safeDt);
        const int startIdx = m_currentPage * kAppsPerPage;
        const int endIdx = std::min(static_cast<int>(m_results.size()), startIdx + kAppsPerPage);
        bool anyIconMoving = false;
        for (int idx = startIdx; idx < endIdx; ++idx) {
            const std::wstring& key = m_results[static_cast<size_t>(idx)].launchPath;
            const D2D1_POINT_2F target = SlotCenterDip(l, idx, m_pageOffset.value);
            auto [it, inserted] = m_iconVisualPos.try_emplace(key, target);
            if (m_dragActive && idx == m_dragIndex) {
                it->second = D2D1::Point2F(m_dragDipX, m_dragDipY);
                anyIconMoving = true;
                continue;
            }
            if (!inserted) {
                const float dx = target.x - it->second.x;
                const float dy = target.y - it->second.y;
                if (std::fabs(dx) > 0.2f || std::fabs(dy) > 0.2f) {
                    it->second.x += dx * smoothAlpha;
                    it->second.y += dy * smoothAlpha;
                    anyIconMoving = true;
                } else {
                    it->second = target;
                }
            }
        }
        if (anyIconMoving) {
            animating = true;
        } else if (!m_dragActive && m_orderDirtyOnSettle) {
            // 所有图标归位静止后再落盘一次，拖拽全程零磁盘 I/O
            m_orderDirtyOnSettle = false;
            CommitLauncherOrder();
        }
    }

    float progress = std::clamp(m_openProgress.value, 0.0f, 1.0f);
    if (m_closing && (!animating || progress <= 0.06f)) {
        DestroyPanelNow();
        return false;
    }

    // 实时刷新背后 WGC 窗口与动态桌面折射（~30Hz 节流）
    const ULONGLONG nowMs = GetTickCount64();
    if (!m_closing && m_gpuOutTex && (nowMs - m_lastBackdropRefreshMs >= 33)) {
        if (UpdateLiveGlassBackground()) {
            m_dirty = true;
        }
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
            return animating || (!m_closing && m_gpuOutTex && m_backdropCapture.HasActiveWindowOverlap());
        }
    }

    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == D2DERR_RECREATE_TARGET) {
        m_ctx->HandleDeviceLost();
    }
    return false;
}

void DrawCrystalGlassPill(
    ID2D1DeviceContext* dc,
    const D2D1_RECT_F& rect,
    float radius,
    bool accentBlue,
    float alpha,
    bool isRail = false)
{
    if (!dc || alpha <= 0.005f) return;
    using Microsoft::WRL::ComPtr;
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rect, radius, radius);

    if (isRail) {
        ComPtr<ID2D1SolidColorBrush> bg;
        if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f * alpha), &bg))) {
            dc->FillRoundedRectangle(rr, bg.Get());
        }
    } else {
        D2D1_GRADIENT_STOP fillStops[3]{
            { 0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, (accentBlue ? 0.16f : 0.10f) * alpha) },
            { 0.50f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.03f * alpha) },
            { 1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, (accentBlue ? 0.10f : 0.06f) * alpha) }
        };
        ComPtr<ID2D1GradientStopCollection> col;
        if (SUCCEEDED(dc->CreateGradientStopCollection(fillStops, 3, &col))) {
            ComPtr<ID2D1LinearGradientBrush> br;
            if (SUCCEEDED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(rect.left, rect.top), D2D1::Point2F(rect.right, rect.bottom)),
                    col.Get(), &br))) {
                dc->FillRoundedRectangle(rr, br.Get());
            }
        }
    }

    // 纯白晶体高光描边（无染色）
    const float hiTop = isRail ? 0.44f : (accentBlue ? 0.72f : 0.50f);
    const float hiMid = isRail ? 0.14f : (accentBlue ? 0.22f : 0.16f);
    const float hiBot = isRail ? 0.28f : (accentBlue ? 0.46f : 0.32f);
    D2D1_GRADIENT_STOP rimStops[3]{
        { 0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, hiTop * alpha) },
        { 0.50f, D2D1::ColorF(1.0f, 1.0f, 1.0f, hiMid * alpha) },
        { 1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, hiBot * alpha) }
    };
    ComPtr<ID2D1GradientStopCollection> rCol;
    if (SUCCEEDED(dc->CreateGradientStopCollection(rimStops, 3, &rCol))) {
        ComPtr<ID2D1LinearGradientBrush> rBr;
        if (SUCCEEDED(dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(rect.left, rect.top), D2D1::Point2F(rect.right, rect.bottom)),
                rCol.Get(), &rBr))) {
            const D2D1_ROUNDED_RECT er = D2D1::RoundedRect(
                D2D1::RectF(rect.left + 0.55f, rect.top + 0.55f, rect.right - 0.55f, rect.bottom - 0.55f),
                std::max(1.0f, radius - 0.55f), std::max(1.0f, radius - 0.55f));
            dc->DrawRoundedRectangle(er, rBr.Get(), isRail ? 0.9f : 1.1f);
        }
    }
}

int LauncherModule::HitTestQuickControl(const GridLayout& l, float dipX, float dipY) const {
    for (int i = 0; i < 6; ++i) {
        if (PtInRectF(l.toggleRects[i], dipX, dipY)) {
            return i;
        }
    }
    for (int i = 0; i < 5; ++i) {
        if (PtInRectF(l.themeSwatchRects[i], dipX, dipY)) {
            return 10 + i;
        }
    }
    if (PtInRectF(l.footerSettingsRect, dipX, dipY)) return 20;
    if (PtInRectF(l.footerLockRect, dipX, dipY)) return 21;
    if (PtInRectF(l.footerNativeStartRect, dipX, dipY)) return 22;
    return -1;
}

void LauncherModule::HandleQuickControlClick(int controlId) {
    if (!m_ctx) return;
    auto& cfg = m_ctx->ConfigMgr().Config();
    switch (controlId) {
    case 0:
        m_ctx->SetThemePreset(cfg.themePreset == "clear" ? "frost" : "clear");
        break;
    case 1:
        m_ctx->SetBulgeEffect(!cfg.bulgeEffect);
        break;
    case 2:
        m_ctx->SetUnifiedBarMode(!cfg.unifiedBarMode);
        break;
    case 3:
        m_ctx->SetExcludeFromCapture(!cfg.excludeFromCapture);
        if (m_overlayHwnd) {
            m_ctx->ApplyCaptureAffinity(m_overlayHwnd);
        }
        break;
    case 4:
        ShellExecuteW(nullptr, L"open", L"ms-settings:network-wifi", nullptr, nullptr, SW_SHOWNORMAL);
        CloseAnimated();
        return;
    case 5:
        ShellExecuteW(nullptr, L"open", L"ms-settings:", nullptr, nullptr, SW_SHOWNORMAL);
        CloseAnimated();
        return;
    case 10: m_ctx->SetThemePreset("frost"); break;
    case 11: m_ctx->SetThemePreset("deep_teal"); break;
    case 12: m_ctx->SetThemePreset("obsidian"); break;
    case 13: m_ctx->SetThemePreset("sand"); break;
    case 14: m_ctx->SetThemePreset("clear"); break;
    case 20:
        CloseAnimated();
        m_ctx->ToggleSettings();
        return;
    case 21:
        CloseAnimated();
        LockWorkStation();
        return;
    case 22: {
        DestroyPanelNow();
        INPUT winTap[2]{};
        winTap[0].type = INPUT_KEYBOARD; winTap[0].ki.wVk = VK_LWIN;
        winTap[1].type = INPUT_KEYBOARD; winTap[1].ki.wVk = VK_LWIN; winTap[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, winTap, sizeof(INPUT));
        return;
    }
    default:
        return;
    }
    m_lastBackdropRefreshMs = 0;
    UpdateLiveGlassBackground();
    m_dirty = true;
    m_ctx->RequestFrame();
}

void LauncherModule::DrawQuickControlsAndFooter(ID2D1DeviceContext* dc, const GridLayout& l, float alpha) {
    if (!m_ctx || !dc) return;
    using Microsoft::WRL::ComPtr;
    const ThemePalette pal = m_ctx->CurrentThemePalette();
    const auto& cfg = m_ctx->ConfigMgr().Config();

    ComPtr<ID2D1SolidColorBrush> priBr, secBr, pillBg, pillStroke, hovBr, accentBr, trackOffBr, knobBr;
    auto mulA = [alpha](D2D1_COLOR_F c) { c.a *= alpha; return c; };
    dc->CreateSolidColorBrush(mulA(pal.textPrimary), &priBr);
    dc->CreateSolidColorBrush(mulA(pal.textSecondary), &secBr);
    dc->CreateSolidColorBrush(mulA(pal.subPillFill), &pillBg);
    dc->CreateSolidColorBrush(mulA(pal.subPillStroke), &pillStroke);
    dc->CreateSolidColorBrush(mulA(pal.hoverFill), &hovBr);
    dc->CreateSolidColorBrush(mulA(pal.accent), &accentBr);
    dc->CreateSolidColorBrush(D2D1::ColorF(pal.isLight ? 0.25f : 1.0f, pal.isLight ? 0.28f : 1.0f, pal.isLight ? 0.34f : 1.0f, 0.22f * alpha), &trackOffBr);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f * alpha), &knobBr);

    if (pillStroke) {
        const float divY = l.toggleRects[0].top - 10.0f;
        dc->DrawLine(D2D1::Point2F(l.panelRect.left + 24.0f, divY), D2D1::Point2F(l.panelRect.right - 24.0f, divY), pillStroke.Get(), 0.8f);
    }

    struct QuickItem {
        const wchar_t* label;
        bool hasToggle;
        bool isOn;
    };
    const QuickItem items[6] = {
        { L"Clear mode（液态玻璃）", true,  cfg.themePreset == "clear" },
        { L"Bulge effect（悬停凸起）", true,  cfg.bulgeEffect },
        { L"Unified bar（融合底栏）", true,  cfg.unifiedBarMode },
        { L"Visible in captures",    true,  !cfg.excludeFromCapture },
        { L"Wi-Fi / 蓝牙设置",        false, false },
        { L"Windows settings  >",    false, false },
    };

    for (int i = 0; i < 6; ++i) {
        const D2D1_RECT_F& r = l.toggleRects[i];
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, 11.0f, 11.0f);
        if (m_hoveredQuickCtrl == i && hovBr) {
            dc->FillRoundedRectangle(rr, hovBr.Get());
        } else if (pillBg) {
            dc->FillRoundedRectangle(rr, pillBg.Get());
        }
        if (pillStroke) {
            dc->DrawRoundedRectangle(rr, pillStroke.Get(), 0.8f);
        }
        if (m_inputFmt && priBr) {
            dc->DrawTextW(items[i].label, static_cast<UINT32>(wcslen(items[i].label)),
                          m_inputFmt.Get(),
                          D2D1::RectF(r.left + 14.0f, r.top, r.right - (items[i].hasToggle ? 54.0f : 12.0f), r.bottom),
                          priBr.Get());
        }
        if (items[i].hasToggle) {
            const float tw = 34.0f;
            const float th = 18.0f;
            const float tx = r.right - tw - 12.0f;
            const float ty = (r.top + r.bottom - th) * 0.5f;
            const D2D1_ROUNDED_RECT tr = D2D1::RoundedRect(D2D1::RectF(tx, ty, tx + tw, ty + th), th * 0.5f, th * 0.5f);
            if (items[i].isOn && accentBr) {
                dc->FillRoundedRectangle(tr, accentBr.Get());
            } else if (trackOffBr) {
                dc->FillRoundedRectangle(tr, trackOffBr.Get());
            }
            if (knobBr) {
                const float kr = 6.5f;
                const float kx = items[i].isOn ? (tx + tw - kr - 2.5f) : (tx + kr + 2.5f);
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, ty + th * 0.5f), kr, kr), knobBr.Get());
            }
        }
    }

    static const char* kPresets[5] = { "frost", "deep_teal", "obsidian", "sand", "clear" };
    if (m_inputFmt && secBr) {
        const float sy = (l.themeSwatchRects[0].top + l.themeSwatchRects[0].bottom) * 0.5f;
        dc->DrawTextW(L"主题", 2, m_inputFmt.Get(),
                      D2D1::RectF(l.panelRect.left + 24.0f, sy - 12.0f, l.panelRect.left + 68.0f, sy + 12.0f),
                      secBr.Get());
    }
    for (int i = 0; i < 5; ++i) {
        const ThemePalette tp = GetThemePalette(kPresets[i]);
        const D2D1_RECT_F& sr = l.themeSwatchRects[i];
        const float cx = (sr.left + sr.right) * 0.5f;
        const float cy = (sr.top + sr.bottom) * 0.5f;
        const bool selected = (cfg.themePreset == kPresets[i]);
        if (selected && accentBr) {
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 11.5f, 11.5f), accentBr.Get(), 2.0f);
        } else if (m_hoveredQuickCtrl == (10 + i) && priBr) {
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 11.0f, 11.0f), priBr.Get(), 1.2f);
        }
        ComPtr<ID2D1SolidColorBrush> swBr;
        if (SUCCEEDED(dc->CreateSolidColorBrush(mulA(tp.swatch), &swBr))) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 8.5f, 8.5f), swBr.Get());
        }
        if (pillStroke) {
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 8.5f, 8.5f), pillStroke.Get(), 0.9f);
        }
    }
    if (m_inputFmt && secBr) {
        const float sy = (l.themeSwatchRects[4].top + l.themeSwatchRects[4].bottom) * 0.5f;
        dc->DrawTextW(pal.label, static_cast<UINT32>(wcslen(pal.label)), m_inputFmt.Get(),
                      D2D1::RectF(l.themeSwatchRects[4].right + 12.0f, sy - 12.0f, l.panelRect.right - 24.0f, sy + 12.0f),
                      secBr.Get());
    }

    if (pillStroke) {
        dc->DrawLine(D2D1::Point2F(l.panelRect.left + 24.0f, l.footerRect.top - 2.0f),
                     D2D1::Point2F(l.panelRect.right - 24.0f, l.footerRect.top - 2.0f), pillStroke.Get(), 0.8f);
    }
    if (m_inputFmt && priBr) {
        dc->DrawTextW(m_userDisplayName.c_str(), static_cast<UINT32>(m_userDisplayName.size()), m_inputFmt.Get(),
                      D2D1::RectF(l.footerRect.left + 4.0f, l.footerRect.top + 4.0f, l.footerSettingsRect.left - 8.0f, l.footerRect.bottom),
                      priBr.Get());
    }
    auto drawFootBtn = [&](const D2D1_RECT_F& r, int ctrlId, const wchar_t* label) {
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, 9.0f, 9.0f);
        if (m_hoveredQuickCtrl == ctrlId && hovBr) {
            dc->FillRoundedRectangle(rr, hovBr.Get());
        } else if (pillBg) {
            dc->FillRoundedRectangle(rr, pillBg.Get());
        }
        if (m_appNameFmt && priBr) {
            dc->DrawTextW(label, static_cast<UINT32>(wcslen(label)), m_appNameFmt.Get(), r, priBr.Get());
        }
    };
    drawFootBtn(l.footerSettingsRect, 20, L"琉光设置");
    drawFootBtn(l.footerLockRect, 21, L"锁屏");
    drawFootBtn(l.footerNativeStartRect, 22, L"原生开始菜单");
}

void LauncherModule::DrawLaunchpad(ID2D1DeviceContext* dc, float progress) {
    GridLayout l = ComputeLayout();
    const float alpha = std::clamp(progress, 0.0f, 1.0f) * (m_draggingToDock ? 0.36f : 1.0f);
    if (alpha <= 0.005f) {
        return;
    }

    const float totalDipW = kPanelW + kShadowPad * 2.0f;
    const float totalDipH = kPanelH + kShadowPad * 2.0f;
    const ThemePalette pal = m_ctx ? m_ctx->CurrentThemePalette() : GetThemePalette("frost");
    if (m_fgBrush) {
        D2D1_COLOR_F c = pal.textPrimary; c.a *= alpha;
        m_fgBrush->SetColor(c);
    }
    if (m_subBrush) {
        D2D1_COLOR_F c = pal.textSecondary; c.a *= alpha;
        m_subBrush->SetColor(c);
    }
    if (m_shadowTxtBrush) {
        m_shadowTxtBrush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, pal.isLight ? 0.0f : 0.42f * alpha));
    }

    if (m_cachedGlassBg) {
        dc->DrawBitmap(m_cachedGlassBg.Get(), D2D1::RectF(0.0f, 0.0f, totalDipW, totalDipH), alpha);
    }
    {
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> sbFill, sbStroke;
        D2D1_COLOR_F fCol = pal.subPillFill; fCol.a *= alpha;
        D2D1_COLOR_F sCol = pal.subPillStroke; sCol.a *= alpha;
        if (SUCCEEDED(dc->CreateSolidColorBrush(fCol, &sbFill))) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(l.searchRect, 14.0f, 14.0f), sbFill.Get());
        }
        if (SUCCEEDED(dc->CreateSolidColorBrush(sCol, &sbStroke))) {
            dc->DrawRoundedRectangle(D2D1::RoundedRect(l.searchRect, 14.0f, 14.0f), sbStroke.Get(), 0.9f);
        }
    }

    // 搜索框左侧放大镜图标
    if (m_subBrush) {
        const float scx = l.searchRect.left + 20.0f;
        const float scy = (l.searchRect.top + l.searchRect.bottom) * 0.5f - 1.0f;
        dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(scx, scy), 5.8f, 5.8f), m_subBrush.Get(), 1.6f);
        dc->DrawLine(D2D1::Point2F(scx + 4.2f, scy + 4.2f), D2D1::Point2F(scx + 8.0f, scy + 8.0f), m_subBrush.Get(), 1.8f);
    }

    // 2. 右上角关闭按钮 ×（悬停时叠加微亮反馈，底板已由 GPU 液态玻璃渲染）
    if (m_closeHovered && m_closeHoverBrush) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(l.closeBtnRect, 10.0f, 10.0f), m_closeHoverBrush.Get());
    }
    if (m_fgBrush && m_hintFmt) {
        dc->DrawTextW(L"×", 1, m_hintFmt.Get(), l.closeBtnRect, m_fgBrush.Get());
    }

    // 3. 搜索框文字 + IME 下划线预编辑文本 + 闪烁光标 + 清空 × 按钮
    if (m_inputFmt && m_fgBrush && m_subBrush) {
        const bool hasText = !m_query.empty() || !m_imeCompStr.empty();
        const float rightLimit = hasText ? (l.clearSearchRect.left - 4.0f) : (l.searchRect.right - 16.0f);
        D2D1_RECT_F textR = D2D1::RectF(l.searchRect.left + 36.0f, l.searchRect.top, rightLimit, l.searchRect.bottom);
        D2D1_RECT_F shR = D2D1::RectF(textR.left, textR.top + 1.2f, textR.right, textR.bottom + 1.2f);
        if (!hasText) {
            const wchar_t* ph = L"搜索应用（支持中文 / 拼音全拼 / 首字母）";
            const UINT32 phLen = static_cast<UINT32>(wcslen(ph));
            if (m_shadowTxtBrush) {
                dc->DrawTextW(ph, phLen, m_inputFmt.Get(), shR, m_shadowTxtBrush.Get());
            }
            dc->DrawTextW(ph, phLen, m_inputFmt.Get(), textR, m_subBrush.Get());
            if (m_caretVisible) {
                const float cy = (l.searchRect.top + l.searchRect.bottom) * 0.5f;
                dc->DrawLine(D2D1::Point2F(textR.left, cy - 8.0f), D2D1::Point2F(textR.left, cy + 8.0f), m_fgBrush.Get(), 1.5f);
            }
        } else {
            const float qW = MeasureTextWidthDip(m_query);
            const float compW = MeasureTextWidthDip(m_imeCompStr);
            if (m_queryAllSelected && !m_query.empty() && m_hoverPillBrush) {
                const float selR = std::min(textR.left + qW + 2.0f, textR.right);
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(textR.left - 2.0f, l.searchRect.top + 7.0f, selR, l.searchRect.bottom - 7.0f), 4.0f, 4.0f),
                    m_hoverPillBrush.Get());
            }
            const std::wstring fullDisp = m_query + m_imeCompStr;
            if (m_shadowTxtBrush) {
                dc->DrawTextW(fullDisp.c_str(), static_cast<UINT32>(fullDisp.size()), m_inputFmt.Get(), shR, m_shadowTxtBrush.Get());
            }
            dc->DrawTextW(fullDisp.c_str(), static_cast<UINT32>(fullDisp.size()), m_inputFmt.Get(), textR, m_fgBrush.Get());
            // IME 预编辑文本底部虚/实下划线提示
            if (!m_imeCompStr.empty()) {
                const float ulL = std::min(textR.left + qW, textR.right);
                const float ulR = std::min(textR.left + qW + compW, textR.right);
                const float ulY = l.searchRect.bottom - 8.5f;
                if (ulR > ulL + 1.0f) {
                    dc->DrawLine(D2D1::Point2F(ulL, ulY), D2D1::Point2F(ulR, ulY), m_fgBrush.Get(), 1.25f);
                }
            }
            // 闪烁输入光标
            if (m_caretVisible && !m_queryAllSelected) {
                const float caretX = std::min(textR.left + qW + compW + 1.5f, textR.right);
                const float cy = (l.searchRect.top + l.searchRect.bottom) * 0.5f;
                dc->DrawLine(D2D1::Point2F(caretX, cy - 8.0f), D2D1::Point2F(caretX, cy + 8.0f), m_fgBrush.Get(), 1.5f);
            }
            // 搜索框右侧清空 × 按钮
            if (m_closeBgBrush && m_closeHoverBrush) {
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(l.clearSearchRect, 8.0f, 8.0f),
                    m_clearSearchHovered ? m_closeHoverBrush.Get() : m_closeBgBrush.Get());
            }
            if (m_hintFmt) {
                dc->DrawTextW(L"×", 1, m_hintFmt.Get(), l.clearSearchRect, m_fgBrush.Get());
            }
        }
    }

    // 3b. 内置计算器 / 网页快捷搜索实时结果条
    if (!m_calcResult.empty() || !m_webSearchLabel.empty()) {
        const D2D1_RECT_F banR = D2D1::RectF(l.searchRect.left, l.gridTop + 4.0f, l.panelRect.right - 24.0f, l.gridTop + 42.0f);
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> banBg, banRim;
        D2D1_COLOR_F accFill = pal.accent; accFill.a = 0.22f * alpha;
        D2D1_COLOR_F accRim = pal.accent; accRim.a = 0.72f * alpha;
        if (SUCCEEDED(dc->CreateSolidColorBrush(accFill, &banBg))) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(banR, 12.0f, 12.0f), banBg.Get());
        }
        if (SUCCEEDED(dc->CreateSolidColorBrush(accRim, &banRim))) {
            dc->DrawRoundedRectangle(D2D1::RoundedRect(banR, 12.0f, 12.0f), banRim.Get(), 1.0f);
        }
        if (m_inputFmt && m_fgBrush) {
            const std::wstring bannerText = !m_calcResult.empty()
                ? (L"= " + m_calcResult + L"    （回车复制到剪贴板）")
                : m_webSearchLabel;
            dc->DrawTextW(bannerText.c_str(), static_cast<UINT32>(bannerText.size()), m_inputFmt.Get(),
                          D2D1::RectF(banR.left + 14.0f, banR.top, banR.right - 14.0f, banR.bottom), m_fgBrush.Get());
        }
    }

    // 4. 应用网格（无匹配时仍完整渲染下部快捷控制与底栏，不再早退留白）
    if (m_results.empty()) {
        if (m_calcResult.empty() && m_webSearchLabel.empty() && m_hintFmt && m_subBrush) {
            const wchar_t* msg = L"未找到匹配的应用（试试输入算式 =128*1.5 或 g 关键词）";
            dc->DrawTextW(msg, static_cast<UINT32>(wcslen(msg)), m_hintFmt.Get(),
                          D2D1::RectF(l.panelRect.left, l.gridTop + 56.0f, l.panelRect.right, l.gridTop + 96.0f), m_subBrush.Get());
        }
        DrawQuickControlsAndFooter(dc, l, alpha);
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
        const int startIdx = page * kAppsPerPage;
        const int endIdx = std::min(static_cast<int>(m_results.size()), startIdx + kAppsPerPage);

        for (int idx = startIdx; idx < endIdx; ++idx) {
            // 正在拖拽的图标脱离网格单独在最顶层绘制
            if (m_dragActive && idx == m_dragIndex) {
                continue;
            }
            const auto& app = m_results[static_cast<size_t>(idx)];
            D2D1_POINT_2F center = SlotCenterDip(l, idx, m_pageOffset.value);
            if (!sliding) {
                auto vit = m_iconVisualPos.find(app.launchPath);
                if (vit != m_iconVisualPos.end()) {
                    center = vit->second;
                }
            }
            const float cx = center.x;
            const float iconCy = center.y;
            const float cellX = cx - l.cellW * 0.5f;
            const float cellY = iconCy - l.cellH * 0.38f;

            const bool isActive = (!m_dragActive && (idx == m_hoveredIndex || idx == m_selectedIndex));
            if (isActive) {
                D2D1_RECT_F hiR = D2D1::RectF(cellX + 6.0f, cellY + 4.0f, cellX + l.cellW - 6.0f, cellY + l.cellH - 6.0f);
                Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> hovFill, hovRim;
                if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f * alpha), &hovFill))) {
                    dc->FillRoundedRectangle(D2D1::RoundedRect(hiR, 14.0f, 14.0f), hovFill.Get());
                }
                if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(0.86f, 0.96f, 1.0f, 0.28f * alpha), &hovRim))) {
                    dc->DrawRoundedRectangle(D2D1::RoundedRect(hiR, 14.0f, 14.0f), hovRim.Get(), 0.85f);
                }
            }

            const float drawSz = 54.0f;
            D2D1_RECT_F iconR = D2D1::RectF(
                cx - drawSz * 0.5f,
                iconCy - drawSz * 0.5f,
                cx + drawSz * 0.5f,
                iconCy + drawSz * 0.5f);

            auto it = m_lazyIcons.find(app.launchPath);
            if (it != m_lazyIcons.end() && it->second) {
                dc->DrawBitmap(it->second.Get(), iconR, alpha, D2D1_INTERPOLATION_MODE_LINEAR);
            }

            if (m_appNameFmt) {
                D2D1_RECT_F nameR = D2D1::RectF(cellX + 4.0f, iconCy + l.iconSize * 0.5f + 8.0f,
                                                cellX + l.cellW - 4.0f, cellY + l.cellH - 6.0f);
                if (m_shadowTxtBrush) {
                    D2D1_RECT_F shR = D2D1::RectF(nameR.left, nameR.top + 1.2f, nameR.right, nameR.bottom + 1.2f);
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

    // 4b. 跨页拖拽边缘热区柔和光晕提示（拖至面板左右 75 DIP 边缘时浮现）
    if (m_dragActive && m_dragEdgeZone != 0) {
        using Microsoft::WRL::ComPtr;
        constexpr float kEdgeW = 75.0f;
        const bool isLeft = (m_dragEdgeZone < 0);
        const D2D1_RECT_F glowR = isLeft
            ? D2D1::RectF(l.panelRect.left, l.panelRect.top + 8.0f, l.panelRect.left + kEdgeW, l.panelRect.bottom - 8.0f)
            : D2D1::RectF(l.panelRect.right - kEdgeW, l.panelRect.top + 8.0f, l.panelRect.right, l.panelRect.bottom - 8.0f);
        D2D1_GRADIENT_STOP stops[2]{
            { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f * alpha) },
            { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f) }
        };
        ComPtr<ID2D1GradientStopCollection> col;
        if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 2, &col))) {
            ComPtr<ID2D1LinearGradientBrush> br;
            const D2D1_POINT_2F p0 = isLeft ? D2D1::Point2F(glowR.left, glowR.top) : D2D1::Point2F(glowR.right, glowR.top);
            const D2D1_POINT_2F p1 = isLeft ? D2D1::Point2F(glowR.right, glowR.top) : D2D1::Point2F(glowR.left, glowR.top);
            if (SUCCEEDED(dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(p0, p1), col.Get(), &br))) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(glowR, kCornerRadius * 0.65f, kCornerRadius * 0.65f), br.Get());
            }
        }
    }

    // 4c. 拖动中的图标跟随光标置顶悬浮绘制（1.10x 放大 + 柔和抬起投影）
    if (m_dragActive && m_dragIndex >= 0 && static_cast<size_t>(m_dragIndex) < m_results.size()) {
        const auto& dragged = m_results[static_cast<size_t>(m_dragIndex)];
        constexpr float kLiftSize = 60.0f; // 54 * 1.10
        if (m_shadowTxtBrush) {
            dc->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(m_dragDipX - kLiftSize * 0.44f, m_dragDipY - kLiftSize * 0.36f + 6.0f,
                                m_dragDipX + kLiftSize * 0.44f, m_dragDipY + kLiftSize * 0.48f + 6.0f),
                    14.0f, 14.0f),
                m_shadowTxtBrush.Get());
        }
        auto it = m_lazyIcons.find(dragged.launchPath);
        if (it != m_lazyIcons.end() && it->second) {
            const D2D1_RECT_F liftR = D2D1::RectF(
                m_dragDipX - kLiftSize * 0.5f,
                m_dragDipY - kLiftSize * 0.5f,
                m_dragDipX + kLiftSize * 0.5f,
                m_dragDipY + kLiftSize * 0.5f);
            dc->DrawBitmap(it->second.Get(), liftR, alpha * 0.98f, D2D1_INTERPOLATION_MODE_LINEAR);
        }
    }

    // 5. 底部液态玻璃滑动页码胶囊（光标滑过即跟随移动，停驻 140ms 自动丝滑翻页）
    if (pages > 1) {
        const float slotW = 28.0f;
        const float railW = static_cast<float>(pages) * slotW + 8.0f;
        const float railH = 26.0f;
        const float railL = l.panelRect.left + (kPanelW - railW) * 0.5f;
        const float railT = l.dotsY - railH * 0.5f;
        if (!m_gpuOutTex) {
            const D2D1_RECT_F railR = D2D1::RectF(railL, railT, railL + railW, railT + railH);
            DrawCrystalGlassPill(dc, railR, 13.0f, false, alpha, true);
        }

        // 跟随光标的液态玻璃滑动胶囊指示器（带速度弹性拉伸）
        float stretch = std::clamp(std::abs(m_pagePillX.velocity) * 0.008f, 0.0f, 5.0f);
        float pillL = railL + 4.0f + m_pagePillX.value - stretch * 0.5f;
        float pillR = pillL + slotW + stretch;
        pillL = std::max(pillL, railL + 2.0f);
        pillR = std::min(pillR, railL + railW - 2.0f);
        const D2D1_RECT_F pillRect = D2D1::RectF(pillL, railT + 2.0f, pillR, railT + railH - 2.0f);
        {
            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> fillBr, rimBr;
            if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(0.49f, 0.83f, 0.99f, 0.34f * alpha), &fillBr))) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(pillRect, 11.0f, 11.0f), fillBr.Get());
            }
            if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(0.90f, 0.97f, 1.0f, 0.82f * alpha), &rimBr))) {
                dc->DrawRoundedRectangle(D2D1::RoundedRect(pillRect, 11.0f, 11.0f), rimBr.Get(), 1.15f);
            }
        }

        const int hiPage = (m_hoveredPageDot >= 0) ? m_hoveredPageDot : m_currentPage;
        for (int p = 0; p < pages; ++p) {
            float sx = railL + 4.0f + static_cast<float>(p) * slotW;
            wchar_t numBuf[8]{};
            swprintf_s(numBuf, L"%d", p + 1);
            if (m_appNameFmt) {
                const D2D1_RECT_F nr = D2D1::RectF(sx, railT, sx + slotW, railT + railH);
                if (m_shadowTxtBrush) {
                    dc->DrawTextW(numBuf, static_cast<UINT32>(wcslen(numBuf)), m_appNameFmt.Get(),
                                  D2D1::RectF(nr.left, nr.top + 1.0f, nr.right, nr.bottom + 1.0f),
                                  m_shadowTxtBrush.Get());
                }
                dc->DrawTextW(numBuf, static_cast<UINT32>(wcslen(numBuf)), m_appNameFmt.Get(),
                              nr, (p == hiPage) ? m_fgBrush.Get() : m_subBrush.Get());
            }
        }
    }

    DrawQuickControlsAndFooter(dc, l, alpha);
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
    case WM_DPICHANGED: {
        const UINT newDpi = HIWORD(wParam);
        if (newDpi >= 72) {
            m_dpiScale = static_cast<float>(newDpi) / 96.0f;
            OnDisplayChanged();
        }
        return 0;
    }
    case kMsgIconReady:
        DrainReadyIcons();
        return 0;

    case WM_IME_STARTCOMPOSITION:
        UpdateImeCompositionWindow();
        return 0;

    case WM_IME_COMPOSITION: {
        HIMC hImc = ImmGetContext(m_overlayHwnd);
        if (hImc) {
            if ((lParam & GCS_COMPSTR) != 0) {
                const LONG bytes = ImmGetCompositionStringW(hImc, GCS_COMPSTR, nullptr, 0);
                if (bytes > 0) {
                    std::wstring comp(static_cast<size_t>(bytes) / sizeof(wchar_t), L'\0');
                    ImmGetCompositionStringW(hImc, GCS_COMPSTR, comp.data(), static_cast<DWORD>(bytes));
                    m_imeCompStr = std::move(comp);
                } else {
                    m_imeCompStr.clear();
                }
                m_caretVisible = true;
                m_dirty = true;
                UpdateImeCompositionWindow();
                if (m_ctx) m_ctx->RequestFrame();
            }
            if ((lParam & GCS_RESULTSTR) != 0) {
                const LONG bytes = ImmGetCompositionStringW(hImc, GCS_RESULTSTR, nullptr, 0);
                if (bytes > 0) {
                    std::wstring res(static_cast<size_t>(bytes) / sizeof(wchar_t), L'\0');
                    ImmGetCompositionStringW(hImc, GCS_RESULTSTR, res.data(), static_cast<DWORD>(bytes));
                    if (m_queryAllSelected) {
                        m_query.clear();
                        m_queryAllSelected = false;
                    }
                    for (wchar_t ch : res) {
                        if (ch >= 0x20 && m_query.size() < 64) {
                            m_query.push_back(ch);
                        }
                    }
                    m_imeCompStr.clear();
                    UpdateSearchResults();
                    if (m_ctx) m_ctx->RequestFrame();
                }
            }
            ImmReleaseContext(m_overlayHwnd, hImc);
        }
        return 0;
    }

    case WM_IME_ENDCOMPOSITION:
        if (!m_imeCompStr.empty()) {
            m_imeCompStr.clear();
            m_dirty = true;
            if (m_ctx) m_ctx->RequestFrame();
        }
        return 0;

    case WM_CHAR: {
        wchar_t ch = static_cast<wchar_t>(wParam);
        if (ch == L'\r' || ch == L'\b' || ch == 0x1B || ch == L'\t') {
            return 0;
        }
        if (ch >= 0x20 && m_query.size() < 64) {
            if (m_queryAllSelected) {
                m_query.clear();
                m_queryAllSelected = false;
            }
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
        const bool ctrlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (ctrlDown && wParam == 'A') {
            if (!m_query.empty()) {
                m_queryAllSelected = true;
                m_dirty = true;
                if (m_ctx) m_ctx->RequestFrame();
            }
            return 0;
        }
        if (ctrlDown && wParam == 'V') {
            PasteClipboardIntoQuery();
            return 0;
        }
        if (wParam == VK_BACK || wParam == VK_DELETE) {
            if (m_queryAllSelected) {
                ClearSearchQuery();
            } else if (!m_query.empty()) {
                m_query.pop_back();
                UpdateSearchResults();
                if (m_ctx) m_ctx->RequestFrame();
            }
            return 0;
        }
        if (wParam == VK_RETURN) {
            if (TryExecuteSpecialQuery()) {
                return 0;
            }
            if (m_selectedIndex >= 0 && static_cast<size_t>(m_selectedIndex) < m_results.size()) {
                LaunchIndex(m_selectedIndex);
            } else if (!m_results.empty()) {
                LaunchIndex(m_currentPage * kAppsPerPage);
            }
            return 0;
        }
        if (wParam == VK_ESCAPE) {
            // Esc：有词先清空，无词再关闭启动台
            if (!m_query.empty() || !m_imeCompStr.empty()) {
                ClearSearchQuery();
            } else {
                CloseAnimated();
            }
            return 0;
        }
        if (wParam == VK_TAB && !m_results.empty()) {
            const int total = static_cast<int>(m_results.size());
            if (m_selectedIndex < 0) {
                m_selectedIndex = 0;
            } else if (shiftDown) {
                m_selectedIndex = (m_selectedIndex - 1 + total) % total;
            } else {
                m_selectedIndex = (m_selectedIndex + 1) % total;
            }
            m_dirty = true;
            GoToPage(m_selectedIndex / kAppsPerPage);
            if (m_ctx) m_ctx->RequestFrame();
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

        // 按住图标拖动 → 超过 GetSystemMetrics(SM_CXDRAG) 进入拖拽态（搜索过滤态禁止重排防清空 launcherOrder）
        if (m_pressIndex >= 0 && !m_dragActive && m_query.empty()) {
            const float dx = m_mouseDipX - m_pressDipX;
            const float dy = m_mouseDipY - m_pressDipY;
            const float dragThresh = std::max(6.0f, static_cast<float>(GetSystemMetrics(SM_CXDRAG)) / m_dpiScale);
            if (dx * dx + dy * dy >= dragThresh * dragThresh) {
                m_dragActive = true;
                m_dragCommitted = true;
                g_launcherDraggingHook = true;
                m_dragIndex = m_pressIndex;
                m_dirty = true;
                if (m_ctx) { m_ctx->RequestFrame(); }
            }
        }
        if (m_dragActive) {
            m_dragDipX = m_mouseDipX;
            m_dragDipY = m_mouseDipY;

            // 同进程启动台 → Dock 拖拽：光标移出启动台面板（或接近 Dock 区域）时切入幽灵图标 + 降透 + 锁定 Dock
            const GridLayout dragLayout = ComputeLayout();
            const bool outsidePanel = !PtInRectF(dragLayout.panelRect, m_mouseDipX, m_mouseDipY);
            if (outsidePanel || m_draggingToDock) {
                POINT screenPt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                ClientToScreen(m_overlayHwnd, &screenPt);
                if (outsidePanel && !m_draggingToDock && m_dragIndex >= 0 && static_cast<size_t>(m_dragIndex) < m_results.size()) {
                    m_draggingToDock = true;
                    KillTimer(m_overlayHwnd, kTimerDragEdgeFlip);
                    m_dragEdgeZone = 0;
                    ShowDragGhost(m_results[static_cast<size_t>(m_dragIndex)].launchPath, screenPt);
                }
                if (m_draggingToDock) {
                    if (!outsidePanel) {
                        // 拖回启动台内部：撤销外部拖放并恢复启动台不透明度
                        m_draggingToDock = false;
                        DestroyDragGhost();
                        if (m_ctx) m_ctx->NotifyDockExternalDragLeave();
                    } else {
                        MoveDragGhost(screenPt);
                        if (m_ctx) m_ctx->NotifyDockExternalDragMove(screenPt);
                        m_dirty = true;
                        if (m_ctx) m_ctx->RequestFrame();
                        return 0;
                    }
                }
            }
            int edgeZone = 0;
            if (m_query.empty() && PageCount() > 1) {
                if (m_mouseDipX <= dragLayout.panelRect.left + 75.0f && m_currentPage > 0) {
                    edgeZone = -1;
                } else if (m_mouseDipX >= dragLayout.panelRect.right - 75.0f && m_currentPage < PageCount() - 1) {
                    edgeZone = +1;
                }
            }
            if (edgeZone != m_dragEdgeZone) {
                m_dragEdgeZone = edgeZone;
                if (m_dragEdgeZone != 0) {
                    SetTimer(m_overlayHwnd, kTimerDragEdgeFlip, 450, nullptr);
                } else {
                    KillTimer(m_overlayHwnd, kTimerDragEdgeFlip);
                }
            }

            // 15% 槽位迟滞防抖 + 真实 Shift-Insert 顺移让位（std::rotate），所有经过图标同步顺移并平滑滑开
            const int target = HitTestAppCellHysteresis(m_mouseDipX, m_mouseDipY);
            if (target >= 0 && m_dragIndex >= 0 && target != m_dragIndex &&
                static_cast<size_t>(target) < m_results.size() &&
                static_cast<size_t>(m_dragIndex) < m_results.size()) {
                if (target > m_dragIndex) {
                    std::rotate(m_results.begin() + m_dragIndex,
                                m_results.begin() + m_dragIndex + 1,
                                m_results.begin() + target + 1);
                } else {
                    std::rotate(m_results.begin() + target,
                                m_results.begin() + m_dragIndex,
                                m_results.begin() + m_dragIndex + 1);
                }
                m_dragIndex = target;
                m_dropTarget = target;
                m_selectedIndex = target;
                m_orderDirtyOnSettle = true;
            }
            m_dirty = true;
            if (m_ctx) { m_ctx->RequestFrame(); }
            return 0;
        }

        GridLayout l = ComputeLayout();
        bool closeHov = PtInRectF(l.closeBtnRect, m_mouseDipX, m_mouseDipY);
        bool clearHov = (!m_query.empty() || !m_imeCompStr.empty()) && PtInRectF(l.clearSearchRect, m_mouseDipX, m_mouseDipY);
        int hit = HitTestAppCell(m_mouseDipX, m_mouseDipY);
        int dotHit = HitTestPageDot(m_mouseDipX, m_mouseDipY);
        int quickHit = HitTestQuickControl(l, m_mouseDipX, m_mouseDipY);
        bool changed = (hit != m_hoveredIndex || closeHov != m_closeHovered ||
                        clearHov != m_clearSearchHovered || dotHit != m_hoveredPageDot ||
                        quickHit != m_hoveredQuickCtrl);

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
            m_clearSearchHovered = clearHov;
            m_hoveredQuickCtrl = quickHit;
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
        if (wParam == kTimerCaretBlink) {
            m_caretVisible = !m_caretVisible;
            m_dirty = true;
            if (m_ctx) m_ctx->RequestFrame();
            return 0;
        }
        if (wParam == kTimerPageDwell) {
            KillTimer(m_overlayHwnd, kTimerPageDwell);
            if (m_dwellPendingPage >= 0 && m_dwellPendingPage != m_currentPage) {
                GoToPage(m_dwellPendingPage);
            }
            m_dwellPendingPage = -1;
        } else if (wParam == kTimerDragEdgeFlip) {
            KillTimer(m_overlayHwnd, kTimerDragEdgeFlip);
            if (m_dragActive && m_dragEdgeZone != 0 &&
                m_dragIndex >= 0 && static_cast<size_t>(m_dragIndex) < m_results.size() &&
                !m_results.empty()) {
                const int pages = PageCount();
                const int nextPage = std::clamp(m_currentPage + m_dragEdgeZone, 0, std::max(0, pages - 1));
                if (nextPage != m_currentPage) {
                    const int lastIdx = static_cast<int>(m_results.size()) - 1;
                    const int target = (m_dragEdgeZone > 0)
                        ? std::min(nextPage * kAppsPerPage, lastIdx)
                        : std::min((nextPage + 1) * kAppsPerPage - 1, lastIdx);
                    if (target != m_dragIndex) {
                        if (target > m_dragIndex) {
                            std::rotate(m_results.begin() + m_dragIndex,
                                        m_results.begin() + m_dragIndex + 1,
                                        m_results.begin() + target + 1);
                        } else {
                            std::rotate(m_results.begin() + target,
                                        m_results.begin() + m_dragIndex,
                                        m_results.begin() + m_dragIndex + 1);
                        }
                        m_dragIndex = target;
                        m_dropTarget = target;
                        m_selectedIndex = target;
                        m_orderDirtyOnSettle = true;
                    }
                    GoToPage(nextPage);
                    // 若仍停留在边缘且还有下一页，继续续订翻页；否则关闭边缘热区光晕
                    if ((m_dragEdgeZone < 0 && m_currentPage > 0) ||
                        (m_dragEdgeZone > 0 && m_currentPage < pages - 1)) {
                        SetTimer(m_overlayHwnd, kTimerDragEdgeFlip, 520, nullptr);
                    } else {
                        m_dragEdgeZone = 0;
                    }
                } else {
                    m_dragEdgeZone = 0;
                }
            } else {
                m_dragEdgeZone = 0;
            }
        }
        return 0;

    case WM_LBUTTONDOWN: {
        const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        GridLayout l = ComputeLayout();
        m_pressIndex = -1;
        m_dragActive = false;
        m_dragCommitted = false;
        m_dragEdgeZone = 0;
        KillTimer(m_overlayHwnd, kTimerDragEdgeFlip);
        m_dragIndex = -1;
        m_dropTarget = -1;
        m_pressDipX = dipX;
        m_pressDipY = dipY;
        if (PtInRectF(l.panelRect, dipX, dipY) && !PtInRectF(l.searchRect, dipX, dipY)) {
            const int hit = HitTestAppCell(dipX, dipY);
            if (hit >= 0) {
                m_pressIndex = hit;
                SetCapture(m_overlayHwnd);
            }
        }
        return 0;
    }

    case WM_LBUTTONUP: {
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        if (GetCapture() == m_overlayHwnd) {
            ReleaseCapture();
        }
        KillTimer(m_overlayHwnd, kTimerDragEdgeFlip);
        m_dragEdgeZone = 0;
        // 强状态锁：只要本次手势触发过拖拽（m_dragCommitted），松手时严禁启动应用
        if (m_dragActive || m_dragCommitted) {
            if (m_draggingToDock) {
                POINT screenPt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                ClientToScreen(m_overlayHwnd, &screenPt);
                DestroyDragGhost();
                bool pinnedToDock = false;
                if (m_ctx && m_dragIndex >= 0 && static_cast<size_t>(m_dragIndex) < m_results.size()) {
                    const auto& app = m_results[static_cast<size_t>(m_dragIndex)];
                    pinnedToDock = m_ctx->NotifyDockExternalDragDrop(app.launchPath, app.name, app.aumid, app.isUwp, screenPt);
                } else if (m_ctx) {
                    m_ctx->NotifyDockExternalDragLeave();
                }
                m_draggingToDock = false;
                m_dragActive = false;
                m_dragCommitted = false;
                m_dragIndex = -1;
                m_dropTarget = -1;
                m_pressIndex = -1;
                if (pinnedToDock) {
                    DestroyPanelNow();
                } else {
                    m_dirty = true;
                    if (m_ctx) m_ctx->RequestFrame();
                }
                return 0;
            }
            if (m_dragIndex >= 0 && m_dragIndex != m_pressIndex) {
                m_orderDirtyOnSettle = true;
            }
            m_dragActive = false;
            m_dragCommitted = false;
            g_launcherDraggingHook = false;
            m_dragIndex = -1;
            m_dropTarget = -1;
            m_pressIndex = -1;
            m_dirty = true;
            if (m_ctx) { m_ctx->RequestFrame(); }
            return 0;
        }
        m_pressIndex = -1;
        // 硬保险：只要按住图标后移动超过阈值，就一定不当成"点击启动"。
        // 之前拖动没被识别时松手会直接把应用启起来，新窗口盖住启动台，看起来就是卡死。
        {
            const bool moved = (std::fabs(dipX - m_pressDipX) > 4.0f ||
                                std::fabs(dipY - m_pressDipY) > 4.0f);
            if (m_pressDipX > 0.0f && m_pressDipY > 0.0f && moved) {
                m_dirty = true;
                if (m_ctx) { m_ctx->RequestFrame(); }
                return 0;
            }
        }
        GridLayout l = ComputeLayout();
        if (!PtInRectF(l.panelRect, dipX, dipY) || PtInRectF(l.closeBtnRect, dipX, dipY)) {
            CloseAnimated();
            return 0;
        }
        if (PtInRectF(l.searchRect, dipX, dipY)) {
            if ((!m_query.empty() || !m_imeCompStr.empty()) && PtInRectF(l.clearSearchRect, dipX, dipY)) {
                ClearSearchQuery();
            } else {
                m_queryAllSelected = false;
                m_caretVisible = true;
                m_dirty = true;
                if (m_ctx) m_ctx->RequestFrame();
            }
            return 0;
        }
        int quickCtrl = HitTestQuickControl(l, dipX, dipY);
        if (quickCtrl >= 0) {
            HandleQuickControlClick(quickCtrl);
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

    case WM_RBUTTONUP: {
        const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        const int hit = HitTestAppCell(dipX, dipY);
        if (hit >= 0) {
            POINT sp{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ClientToScreen(m_overlayHwnd, &sp);
            ShowAppContextMenu(hit, sp);
        }
        return 0;
    }

    case WM_CAPTURECHANGED:
        if (reinterpret_cast<HWND>(lParam) != m_overlayHwnd) {
            KillTimer(m_overlayHwnd, kTimerDragEdgeFlip);
            DestroyDragGhost();
            if (m_draggingToDock && m_ctx) {
                m_ctx->NotifyDockExternalDragLeave();
            }
            m_draggingToDock = false;
            g_launcherDraggingHook = false;
            m_dragEdgeZone = 0;
            m_pressIndex = -1;
            m_dragActive = false;
            m_dragIndex = -1;
            m_dropTarget = -1;
            m_dirty = true;
            if (m_ctx) { m_ctx->RequestFrame(); }
        }
        return 0;

    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        if (delta > 0) {
            GoToPage(m_currentPage - 1);
        } else if (delta < 0) {
            GoToPage(m_currentPage + 1);
        }
        return 0;
    }

    case kMsgOutsideClickClose:
        if (!m_dragActive && !m_draggingToDock) {
            CloseAnimated();
        }
        return 0;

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
