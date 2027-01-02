#include "modules/dock/DockWindow.h"
#include "core/AppContext.h"
#include "core/WorkerPool.h"
#include "core/ClickAuditLog.h"
#include "core/GlassBackdrop.h"
#include "core/WindowPreviewPopup.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <propsys.h>
#include <propkey.h>
#include <windowsx.h>
#include <ole2.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <filesystem>

namespace lg {

namespace {
constexpr wchar_t kOverlayClassName[] = L"LiquidGlassDockOverlay";
constexpr wchar_t kDockHitClassName[] = L"LiquidGlassDockHit";
constexpr wchar_t kBackdropClassName[] = L"LiquidGlassDockBackdrop";
DockWindow* g_smartHideDockInstance = nullptr;

inline void ApplyDockFramelessDwm(HWND hwnd) {
    if (!hwnd) {
        return;
    }
    const COLORREF noBorder = 0xFFFFFFFEu; // DWMWA_COLOR_NONE
    DwmSetWindowAttribute(hwnd, 34 /*DWMWA_BORDER_COLOR*/, &noBorder, sizeof(noBorder));
    const DWORD noRound = 1u; // DWMWCP_DONOTROUND
    DwmSetWindowAttribute(hwnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &noRound, sizeof(noRound));
}
constexpr UINT kMenuIdLaunchNew = 41001;
constexpr UINT kMenuIdUnpin = 41002;
constexpr UINT kMenuIdPinToDock = 41003;
constexpr UINT kMenuIdOpenRecycle = 41004;
constexpr UINT kMenuIdEmptyRecycle = 41005;
constexpr UINT kMenuIdRestoreBuiltins = 41006;
constexpr UINT kMenuIdAddApp = 41007;
constexpr UINT kMenuIdAddFolder = 41008;
constexpr UINT kMenuIdMoveLeft = 41009;
constexpr UINT kMenuIdMoveRight = 41010;
constexpr UINT kMenuIdSaveDockLayout = 41011;
} // namespace

DockWindow::~DockWindow() {
    Destroy();
}

void DockWindow::LoadAppearanceFromConfig() {
    if (!m_ctx) {
        return;
    }
    const auto& cfg = m_ctx->ConfigMgr().Config();
    m_baseIconSize = std::clamp(cfg.iconSize, 32.0f, 72.0f);
    m_maxScale = std::clamp(cfg.maxScale, 1.0f, 2.0f);
    m_capsuleRadius = std::clamp(cfg.dockCornerRadius, 8.0f, 28.0f);
    m_userOpacity = std::clamp(cfg.dockOpacity, 0.35f, 1.0f);
    m_iconSpacing = std::clamp(cfg.dockIconSpacing, 4.0f, 24.0f);
    m_reach = std::clamp(cfg.dockReach, 1.6f, 4.0f);
    m_edge = ClampDockEdge(cfg.dockEdge);
    m_positionMode = std::clamp(cfg.dockPositionMode, 0, 2);
    m_positionOffset = std::clamp(cfg.dockPositionOffset, 0.0f, 50.0f);
    m_reflection = cfg.dockReflection;
    m_reflectionRatio = std::clamp(cfg.dockReflectionRatio, 0.0f, 100.0f) / 100.0f;
}

IFACEMETHODIMP DockDropTarget::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    if (riid == IID_IUnknown || riid == IID_IDropTarget) {
        *ppv = static_cast<IDropTarget*>(this);
        AddRef();
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

IFACEMETHODIMP_(ULONG) DockDropTarget::AddRef() {
    return static_cast<ULONG>(InterlockedIncrement(&m_ref));
}

IFACEMETHODIMP_(ULONG) DockDropTarget::Release() {
    const LONG now = InterlockedDecrement(&m_ref);
    if (now == 0) {
        delete this;
    }
    return static_cast<ULONG>(now);
}

IFACEMETHODIMP DockDropTarget::DragEnter(IDataObject* /*dataObj*/, DWORD /*keyState*/, POINTL pt, DWORD* effect) {
    if (effect) {
        *effect = DROPEFFECT_COPY;
    }
    if (m_owner) {
        m_owner->OnOleDragOver(pt);
    }
    return S_OK;
}

IFACEMETHODIMP DockDropTarget::DragOver(DWORD /*keyState*/, POINTL pt, DWORD* effect) {
    if (effect) {
        *effect = DROPEFFECT_COPY;
    }
    if (m_owner) {
        m_owner->OnOleDragOver(pt);
    }
    return S_OK;
}

IFACEMETHODIMP DockDropTarget::DragLeave() {
    if (m_owner) {
        m_owner->OnOleDragLeave();
    }
    return S_OK;
}

IFACEMETHODIMP DockDropTarget::Drop(IDataObject* dataObj, DWORD /*keyState*/, POINTL pt, DWORD* effect) {
    if (effect) {
        *effect = DROPEFFECT_COPY;
    }
    if (m_owner) {
        m_owner->OnOleDrop(dataObj, pt);
    }
    return S_OK;
}

void DockWindow::ComputeDropIndex(float dipX, float dipY) {
    const bool vertical = IsVerticalEdge(m_edge);
    constexpr float kAccept = 24.0f;   // 接受区 = 胶囊 ±24 DIP（Lume DropAcceptPadding）
    float l = 0.0f, t = 0.0f, r = 0.0f, b = 0.0f;
    if (!vertical) {
        l = m_capsuleAlongStart;
        r = l + m_capsuleWidth.value;
        t = m_capsuleAcrossStart;
        b = t + m_capsuleThickness;
    } else {
        t = m_capsuleAlongStart;
        b = t + m_capsuleWidth.value;
        l = m_capsuleAcrossStart;
        r = l + m_capsuleThickness;
    }
    if (dipX < l - kAccept || dipX > r + kAccept || dipY < t - kAccept || dipY > b + kAccept) {
        m_dropIndex = -1;
        return;
    }
    const float along = vertical ? dipY : dipX;
    int idx = 0;
    for (const auto& item : m_items) {
        const float center = vertical ? item.centerY : item.centerX;
        if (along > center) {
            ++idx;
        }
    }
    m_dropIndex = idx;
}

void DockWindow::OnOleDragOver(POINTL pt) {
    if (!m_overlayHwnd) {
        return;
    }
    // 拖拽期间强制锁定 Dock 可见（挂起智能避让）
    m_externalDragLocked = true;
    if (m_hideShift.target > 0.1f) {
        m_hideShift.target = 0.0f;
        m_lastOverlayW = 0;
    }
    POINT client{ pt.x, pt.y };
    ScreenToClient(m_overlayHwnd, &client);
    const float dipX = static_cast<float>(client.x) / m_dpiScale;
    const float dipY = static_cast<float>(client.y) / m_dpiScale;
    const int before = m_dropIndex;
    ComputeDropIndex(dipX, dipY);
    m_dropGap.target = (m_dropIndex >= 0) ? (m_baseIconSize * m_layoutIconScale + m_iconSpacing) : 0.0f;
    if (m_dropIndex != before || !m_isDragHovering) {
        m_isDragHovering = (m_dropIndex >= 0);
        m_dirty = true;
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
    }
}

void DockWindow::OnOleDragLeave() {
    m_externalDragLocked = false;
    m_dropIndex = -1;
    m_dropGap.target = 0.0f;
    m_isDragHovering = false;
    m_dirty = true;
    EvaluateSmartHide();
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

bool DockWindow::HandleExternalDragMove(POINT screenPt) {
    if (!m_overlayHwnd) {
        return false;
    }
    // 启动台同进程拖拽期间：强制唤出并锁定 Dock 可见，支持上方 30px 容差区
    m_externalDragLocked = true;
    if (m_hideShift.target > 0.1f) {
        m_hideShift.target = 0.0f;
        m_lastOverlayW = 0;
        m_dirty = true;
        if (m_ctx) m_ctx->RequestFrame();
    }
    POINT client = screenPt;
    ScreenToClient(m_overlayHwnd, &client);
    const float dipX = static_cast<float>(client.x) / m_dpiScale;
    const float dipY = static_cast<float>(client.y) / m_dpiScale;
    const bool vertical = IsVerticalEdge(m_edge);
    const float capL = vertical ? m_capsuleAcrossStart : m_capsuleAlongStart;
    const float capT = vertical ? m_capsuleAlongStart : m_capsuleAcrossStart;
    const float capR = capL + (vertical ? m_capsuleThickness : m_capsuleWidth.value);
    const float capB = capT + (vertical ? m_capsuleWidth.value : m_capsuleThickness);
    const float topTolDip = 30.0f / std::max(0.5f, m_dpiScale);
    const bool inZone = (dipX >= capL - 28.0f && dipX <= capR + 28.0f &&
                         dipY >= capT - topTolDip && dipY <= capB + 28.0f);
    if (inZone) {
        const float along = vertical ? dipY : dipX;
        int idx = 0;
        for (const auto& item : m_items) {
            const float center = vertical ? item.centerY : item.centerX;
            if (along > center) {
                ++idx;
            }
        }
        m_dropIndex = idx;
        m_dropGap.target = m_baseIconSize * m_layoutIconScale + m_iconSpacing;
        m_isDragHovering = true;
    } else {
        m_dropIndex = -1;
        m_dropGap.target = 0.0f;
        m_isDragHovering = false;
    }
    m_dirty = true;
    if (m_ctx) m_ctx->RequestFrame();
    return inZone;
}

void DockWindow::HandleExternalDragLeave() {
    OnOleDragLeave();
}

int DockWindow::ResolvePinnedInsertIndex() const {
    const int insertIdx = std::max(0, m_dropIndex);
    int insertAtPinned = 0;
    for (int i = 0; i < insertIdx && static_cast<size_t>(i) < m_items.size(); ++i) {
        if (m_items[static_cast<size_t>(i)].kind == DockItemKind::PinnedApp) {
            ++insertAtPinned;
        }
    }
    return insertAtPinned;
}

void DockWindow::OnOleDrop(IDataObject* dataObj, POINTL pt) {
    const int insertAtPinned = ResolvePinnedInsertIndex();
    OnOleDragLeave();
    if (!dataObj) {
        return;
    }
    std::vector<std::wstring> paths;

    // 1. 解析标准文件/快捷方式拖放（CF_HDROP）
    FORMATETC fmtDrop{ CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    STGMEDIUM stg{};
    if (SUCCEEDED(dataObj->GetData(&fmtDrop, &stg))) {
        if (HDROP hDrop = static_cast<HDROP>(GlobalLock(stg.hGlobal))) {
            const UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
            paths.reserve(count);
            for (UINT i = 0; i < count; ++i) {
                const UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
                if (len > 0) {
                    std::wstring buf(len + 1, L'\0');
                    DragQueryFileW(hDrop, i, buf.data(), len + 1);
                    buf.resize(len);
                    paths.push_back(std::move(buf));
                }
            }
            GlobalUnlock(stg.hGlobal);
        }
        ReleaseStgMedium(&stg);
    }

    // 2. 回退解析 CFSTR_SHELLIDLIST（支持从桌面或 AppsFolder 拖入 UWP 应用快捷方式）
    if (paths.empty()) {
        static const CLIPFORMAT cfIdList = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_SHELLIDLIST));
        FORMATETC fmtId{ cfIdList, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
        STGMEDIUM stgId{};
        if (SUCCEEDED(dataObj->GetData(&fmtId, &stgId))) {
            if (auto* cida = static_cast<const CIDA*>(GlobalLock(stgId.hGlobal))) {
                auto getPidl = [cida](UINT idx) -> PCUIDLIST_RELATIVE {
                    return reinterpret_cast<PCUIDLIST_RELATIVE>(
                        reinterpret_cast<const BYTE*>(cida) + cida->aoffset[idx]);
                };
                PCIDLIST_ABSOLUTE parentPidl = reinterpret_cast<PCIDLIST_ABSOLUTE>(getPidl(0));
                for (UINT i = 1; i <= cida->cidl; ++i) {
                    Microsoft::WRL::ComPtr<IShellItem> item;
                    if (SUCCEEDED(SHCreateShellItem(parentPidl, nullptr,
                                                    reinterpret_cast<PCUITEMID_CHILD>(getPidl(i)), &item)) && item) {
                        PWSTR fsPath = nullptr;
                        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &fsPath)) && fsPath) {
                            paths.emplace_back(fsPath);
                            CoTaskMemFree(fsPath);
                            continue;
                        }
                        Microsoft::WRL::ComPtr<IShellItem2> item2;
                        if (SUCCEEDED(item.As(&item2)) && item2) {
                            PWSTR aumidRaw = nullptr;
                            if (SUCCEEDED(item2->GetString(PKEY_AppUserModel_ID, &aumidRaw)) && aumidRaw) {
                                paths.emplace_back(std::wstring(L"shell:AppsFolder\\") + aumidRaw);
                                CoTaskMemFree(aumidRaw);
                            }
                        }
                    }
                }
                GlobalUnlock(stgId.hGlobal);
            }
            ReleaseStgMedium(&stgId);
        }
    }
    (void)pt;

    if (paths.empty() || !m_callbacks.onFilesDropped) {
        return;
    }
    m_callbacks.onFilesDropped(paths, insertAtPinned);
}

bool DockWindow::GetIconScreenCenterByExe(const std::wstring& exeNameLower, POINT& out) const {
    if (!m_overlayHwnd || exeNameLower.empty()) {
        return false;
    }
    for (const auto& item : m_items) {
        if (item.targetPath.empty()) {
            continue;
        }
        const size_t slash = item.targetPath.find_last_of(L"\\/");
        std::wstring base = (slash == std::wstring::npos) ? item.targetPath : item.targetPath.substr(slash + 1);
        for (auto& ch : base) {
            ch = static_cast<wchar_t>(towlower(static_cast<wint_t>(ch)));
        }
        if (base != exeNameLower) {
            continue;
        }
        POINT pt{};
        pt.x = static_cast<LONG>(std::lround(item.centerX * m_dpiScale));
        // 收进图标下沿，更贴近「吸进 dock」的落点
        pt.y = static_cast<LONG>(std::lround((item.centerY + item.drawSize * 0.42f) * m_dpiScale));
        ClientToScreen(m_overlayHwnd, &pt);
        out = pt;
        return true;
    }
    return false;
}

POINT DockWindow::GetCapsuleScreenCenter() const {
    POINT pt{ 0, 0 };
    if (!m_overlayHwnd) {
        return pt;
    }
    const bool vertical = IsVerticalEdge(m_edge);
    const float alongCenter = m_capsuleAlongStart + m_capsuleWidth.value * 0.5f;
    const float acrossCenter = m_capsuleAcrossStart + m_capsuleThickness * 0.5f;
    pt.x = static_cast<LONG>(std::lround((vertical ? acrossCenter : alongCenter) * m_dpiScale));
    pt.y = static_cast<LONG>(std::lround((vertical ? alongCenter : acrossCenter) * m_dpiScale));
    ClientToScreen(m_overlayHwnd, &pt);
    return pt;
}

bool DockWindow::Create(AppContext& ctx, Callbacks callbacks) {
    m_ctx = &ctx;
    m_callbacks = std::move(callbacks);
    m_isLightTheme = ctx.IsLightTheme();
    LoadAppearanceFromConfig();

    HINSTANCE hInst = ctx.Instance();

    WNDCLASSEXW wcOverlay{};
    wcOverlay.cbSize = sizeof(wcOverlay);
    wcOverlay.lpfnWndProc = &DockWindow::OverlayWndProc;
    wcOverlay.hInstance = hInst;
    wcOverlay.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wcOverlay.lpszClassName = kOverlayClassName;
    RegisterClassExW(&wcOverlay);

    WNDCLASSEXW wcBackdrop{};
    wcBackdrop.cbSize = sizeof(wcBackdrop);
    wcBackdrop.lpfnWndProc = &DockWindow::BackdropWndProc;
    wcBackdrop.hInstance = hInst;
    wcBackdrop.lpszClassName = kBackdropClassName;
    RegisterClassExW(&wcBackdrop);

    WNDCLASSEXW wcHit{};
    wcHit.cbSize = sizeof(wcHit);
    wcHit.lpfnWndProc = &DockWindow::HitWndProc;
    wcHit.hInstance = hInst;
    wcHit.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wcHit.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wcHit.lpszClassName = kDockHitClassName;
    RegisterClassExW(&wcHit);

    // 获取主显示器 DPI、工作区与物理屏幕范围
    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);
    m_workArea = mi.rcWork;
    m_monitorArea = mi.rcMonitor;

    // 1. 纯渲染窗：WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT（严禁调 SetLayeredWindowAttributes），实现 100% 跨进程鼠标穿透
    m_overlayHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kOverlayClassName,
        L"LiquidGlassDock",
        WS_POPUP,
        0, 0, 200, 100,
        nullptr,
        nullptr,
        hInst,
        this);
    if (!m_overlayHwnd) {
        Destroy();
        return false;
    }
    ApplyDockFramelessDwm(m_overlayHwnd);
    ctx.ApplyCaptureAffinity(m_overlayHwnd);

    // 2. 纯交互碰撞窗：WS_EX_LAYERED + alpha=1（肉眼全透且 100% 接收鼠标与拖放）+ SetWindowRgn 贴合可见胶囊区
    m_hitHwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kDockHitClassName,
        L"LiquidGlassDockHit",
        WS_POPUP,
        0, 0, 200, 100,
        nullptr,
        nullptr,
        hInst,
        this);
    if (m_hitHwnd) {
        SetLayeredWindowAttributes(m_hitHwnd, 0, 1, LWA_ALPHA);
    }

    UINT dpi = GetDpiForWindow(m_overlayHwnd);
    m_dpiScale = static_cast<float>(dpi) / 96.0f;

    // 启用文件/文件夹拖放与 OLE 拖放（绑定在交互碰撞窗 m_hitHwnd 上）
    HWND interactHwnd = m_hitHwnd ? m_hitHwnd : m_overlayHwnd;
    DragAcceptFiles(interactHwnd, TRUE);
    ChangeWindowMessageFilterEx(interactHwnd, WM_DROPFILES, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(interactHwnd, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(interactHwnd, 0x0049 /*WM_COPYGLOBALDATA*/, MSGFLT_ALLOW, nullptr);

    // 注册 OLE 拖放目标（确保 OleInitialize 已就绪）：拖动过程中实时给出插入位置，用于图标之间开缝
    if (!m_oleInitialized && SUCCEEDED(OleInitialize(nullptr))) {
        m_oleInitialized = true;
    }
    if (!m_dropTarget) {
        m_dropTarget = new (std::nothrow) DockDropTarget(this);
        if (m_dropTarget) {
            if (FAILED(RegisterDragDrop(interactHwnd, m_dropTarget))) {
                m_dropTarget->Release();
                m_dropTarget = nullptr;
            }
        }
    }

    UpdateLayoutMetrics(true);
    SyncWindowBounds();

    if (!m_renderer.Initialize(
            ctx.Graphics(),
            m_overlayHwnd,
            static_cast<UINT>(std::max(m_overlayW, 1)),
            static_cast<UINT>(std::max(m_overlayH, 1)),
            m_dpiScale)) {
        Destroy();
        return false;
    }

    ShowWindow(m_overlayHwnd, SW_SHOWNOACTIVATE);
    if (m_hitHwnd) {
        SyncHitWindowRegion(true);
        ShowWindow(m_hitHwnd, SW_SHOWNOACTIVATE);
        SetWindowPos(m_hitHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        m_allowElevate = true;
        SetWindowPos(m_overlayHwnd, m_hitHwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        m_allowElevate = false;
    }
    ClickAuditLog::Instance().LogWindowState("DockRenderHwnd", m_overlayHwnd);
    ClickAuditLog::Instance().LogWindowState("DockHitHwnd", m_hitHwnd);
    m_isVisible = true;
    m_opacity.Snap(1.0f);

    m_ctx->RegisterTransientPopupCloser(this, [this]() {
        ClosePreview();
    });
    m_ctx->SetDockVisibleTopProvider([this]() -> int {
        if (!m_overlayHwnd || !m_isVisible || m_edge != DockEdge::Bottom || m_hideShift.value > 0.5f) {
            return 0;
        }
        POINT capTop{ 0, static_cast<LONG>(std::lround(m_capsuleAcrossStart * m_dpiScale)) };
        ClientToScreen(m_overlayHwnd, &capTop);
        return capTop.y;
    });
    m_ctx->RegisterScreenshotYieldHandler(this, [this](HWND shotHwnd) {
        if (!m_overlayHwnd) return;
        if (shotHwnd && IsWindow(shotHwnd)) {
            // 截图期间绝不隐藏 Dock（无闪烁），仅让位于截图工具栏下方并暂停底边自动唤出
            KillTimer(m_overlayHwnd, kTimerSmartEdgePoll);
            m_allowElevate = true;
            SetWindowPos(m_overlayHwnd, shotHwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            if (m_hitHwnd) {
                SetWindowPos(m_hitHwnd, shotHwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
            m_allowElevate = false;
        } else {
            m_allowElevate = true;
            SetWindowPos(m_overlayHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            if (m_hitHwnd) {
                SetWindowPos(m_hitHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
            if (m_previewHwnd && IsWindowVisible(m_previewHwnd)) {
                SetWindowPos(m_previewHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
            m_allowElevate = false;
            EvaluateSmartHide();
        }
    });

    InstallSmartHideHooks();
    EvaluateSmartHide();

    return true;
}

void DockWindow::Destroy() {
    if (m_ctx) {
        m_ctx->SetDockVisibleTopProvider(nullptr);
        m_ctx->UnregisterTransientPopupCloser(this);
        m_ctx->UnregisterScreenshotYieldHandler(this);
    }
    UninstallSmartHideHooks();
    if (m_overlayHwnd) {
        KillTimer(m_overlayHwnd, kTimerSmartEdgePoll);
        KillTimer(m_overlayHwnd, kTimerSmartLeave);
        KillTimer(m_overlayHwnd, kTimerAutoHidePoll);
    }
    ClosePreview();
    m_renderer.Shutdown();
    m_hitDcompTarget.Reset();
    if (m_dropTarget) {
        if (m_hitHwnd) {
            RevokeDragDrop(m_hitHwnd);
        } else if (m_overlayHwnd) {
            RevokeDragDrop(m_overlayHwnd);
        }
        m_dropTarget->Release();
        m_dropTarget = nullptr;
    }
    if (m_hitHwnd) {
        DestroyWindow(m_hitHwnd);
        m_hitHwnd = nullptr;
    }
    if (m_overlayHwnd) {
        DestroyWindow(m_overlayHwnd);
        m_overlayHwnd = nullptr;
    }
    if (m_oleInitialized) {
        OleUninitialize();
        m_oleInitialized = false;
    }
    if (m_backdropHwnd) {
        DestroyWindow(m_backdropHwnd);
        m_backdropHwnd = nullptr;
    }
    m_items.clear();
    m_separatorXs.clear();
}

void DockWindow::ApplyBackdropAcrylic(bool /*isLightTheme*/) {
    GlassBackdrop::ApplyAcrylic(m_backdropHwnd, 0x06000000u);
}

void DockWindow::UpdateBackdropRoundRegion(int widthPx, int heightPx, int /*radiusPx*/) {
    if (!m_backdropHwnd || widthPx <= 0 || heightPx <= 0) {
        return;
    }
    if (widthPx == m_lastBackdropW && heightPx == m_lastBackdropH) {
        return;
    }
    m_lastBackdropW = widthPx;
    m_lastBackdropH = heightPx;

    GlassBackdrop::ApplyRoundedClip(m_backdropHwnd, widthPx, heightPx, m_capsuleRadius, m_dpiScale);
}

void DockWindow::SetItems(std::vector<DockIconViewModel> items) {
    // 继承已有图标的弹簧缩放与点击弹跳状态，避免刷新运行态时图标闪烁跳变
    const auto oldItems = std::move(m_items);
    m_items = std::move(items);
    for (auto& nw : m_items) {
        for (const auto& old : oldItems) {
            if (old.kind == nw.kind && old.builtin == nw.builtin && old.targetPath == nw.targetPath) {
                nw.scale = old.scale;
                nw.liftY = old.liftY;
                nw.clickBounce = old.clickBounce;
                break;
            }
        }
    }
    if (m_hoveredIndex >= static_cast<int>(m_items.size())) {
        m_hoveredIndex = -1;
        m_tooltipAlpha.target = 0.0f;
    }
    UpdateLayoutMetrics(oldItems.empty());
    SyncWindowBounds();
    SyncHitWindowRegion(true);
    m_dirty = true;
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

float DockWindow::MagnificationAt(float distanceDip) const {
    // 对齐 Lume：t = d / ((IconSize + spacing) * Reach)，衰减 = (1 - t^2)^2
    const float eff = m_baseIconSize * m_layoutIconScale;
    const float span = (eff + m_iconSpacing * m_layoutIconScale) * m_reach;
    if (span <= 0.5f) {
        return 1.0f;
    }
    const float t = std::fabs(distanceDip) / span;
    if (t >= 1.0f) {
        return 1.0f;
    }
    const float k = 1.0f - t * t;
    return 1.0f + (m_maxScale - 1.0f) * k * k;
}

void DockWindow::UpdateLayoutMetrics(bool snapGeometry) {
    const size_t count = m_items.size();
    const bool vertical = IsVerticalEdge(m_edge);
    // 沿主轴 / 交叉轴的内边距互换
    const float padAlong = vertical ? m_capsulePadY : m_capsulePadX;
    const float padAcross = vertical ? m_capsulePadX : m_capsulePadY;

    const bool taskbarHidden = m_ctx && m_ctx->ConfigMgr().Config().hideSystemTaskbar;
    // 任务栏被隐藏后 rcWork 会扩展到全屏：优先对齐真实状态栏顶边，无状态栏时回退 48 DIP
    RECT anchorSource = taskbarHidden ? m_monitorArea : m_workArea;
    if (taskbarHidden) {
        const int barTopPx = m_ctx ? m_ctx->StatusBarTopPx() : 0;
        if (barTopPx > m_monitorArea.top + 80) {
            anchorSource.bottom = std::min(anchorSource.bottom, static_cast<LONG>(barTopPx - 2));
        } else {
            const int nativeBarPx = static_cast<int>(std::lround(48.0f * m_dpiScale));
            anchorSource.bottom -= nativeBarPx;
        }
    }
    const RECT& anchorRect = anchorSource;
    const int anchorW = anchorRect.right - anchorRect.left;
    const int anchorH = anchorRect.bottom - anchorRect.top;
    const int anchorAlongPx = vertical ? anchorH : anchorW;
    const float marginDip = static_cast<float>(m_ctx ? m_ctx->ConfigMgr().Config().bottomMargin : 12);
    const int marginPx = static_cast<int>(std::lround(marginDip * m_dpiScale));

    // 主轴放不下时整体等比缩小（对齐 Lume 的可用空间钳制）；
    // 用静止尺寸估算，避免弹簧动画过程中反复触发缩放
    size_t sepCount = 0;
    float staticLength = 0.0f;
    for (size_t i = 0; i < count; ++i) {
        if (i > 0) {
            if (m_items[i].section != m_items[i - 1].section) {
                staticLength += m_separatorGap;
                ++sepCount;
            } else {
                staticLength += m_iconSpacing;
            }
        }
        staticLength += m_baseIconSize;
    }
    if (count == 0) {
        staticLength = m_baseIconSize * 2.0f;
    }

    const float availableDip = static_cast<float>(anchorAlongPx) / m_dpiScale - marginDip * 2.0f;
    const float neededDip = staticLength + padAlong * 2.0f;
    float layoutScale = 1.0f;
    if (neededDip > 1.0f && availableDip > 1.0f && neededDip > availableDip) {
        layoutScale = std::clamp(availableDip / neededDip, 0.35f, 1.0f);
    }
    m_layoutIconScale = layoutScale;
    const float effIcon = m_baseIconSize * layoutScale;

    float contentLength = 0.0f;
    if (count == 0) {
        contentLength = effIcon * 2.0f;
    } else {
        for (size_t i = 0; i < count; ++i) {
            if (i > 0) {
                if (m_items[i].section != m_items[i - 1].section) {
                    contentLength += m_separatorGap * layoutScale;
                } else {
                    contentLength += m_iconSpacing * layoutScale;
                }
            }
            contentLength += effIcon * m_items[i].scale.value;
        }
        // 外部拖放开缝占用主轴空间，保证胶囊随缝隙一起变宽
        if (m_dropIndex >= 0 && m_dropGap.value > 0.5f) {
            contentLength += m_dropGap.value;
        }
    }

    const float targetAlong = contentLength + padAlong * 2.0f;
    if (snapGeometry) {
        m_capsuleWidth.Snap(targetAlong);
    } else {
        m_capsuleWidth.target = targetAlong;
    }

    const float thickness = effIcon + padAcross * 2.0f;
    m_capsuleThickness = thickness;

    const float maxPossibleLength = (count == 0)
        ? (effIcon * 2.0f)
        : (static_cast<float>(count) * effIcon * m_maxScale +
           static_cast<float>(count > sepCount + 1 ? count - 1 - sepCount : 0) * m_iconSpacing * layoutScale +
           static_cast<float>(sepCount) * m_separatorGap * layoutScale);

    // 放大方向需要额外空间（m_topHeadroom），主轴两端留白（m_sideHeadroom）
    const float magnifyRoom = m_topHeadroom;
    const float alongRoom = m_sideHeadroom;

    const float along = m_capsuleWidth.value;
    const int capsuleAlongPx = static_cast<int>(std::lround(along * m_dpiScale));
    const int capsuleAcrossPx = static_cast<int>(std::lround(thickness * m_dpiScale));
    const int magnifyPx = static_cast<int>(std::lround(magnifyRoom * m_dpiScale));
    const int alongRoomPx = static_cast<int>(std::lround(alongRoom * m_dpiScale));

    // 主轴锚点：居中 / 靠起始边 / 靠结束边，再按偏移百分比向中心收回
    int alongPos = 0;
    if (m_positionMode == 1) {
        alongPos = 0;
    } else if (m_positionMode == 2) {
        alongPos = anchorAlongPx - capsuleAlongPx;
    } else {
        alongPos = (anchorAlongPx - capsuleAlongPx) / 2;
    }
    if (m_positionOffset > 0.0f && m_positionMode != 0) {
        const int half = (anchorAlongPx - capsuleAlongPx) / 2;
        const int shift = static_cast<int>(std::lround(
            static_cast<float>(half) * (m_positionOffset / 100.0f)));
        alongPos += (m_positionMode == 1) ? shift : -shift;
    }

    // 背板（胶囊本体）贴停靠边
    switch (m_edge) {
    case DockEdge::Bottom:
        m_backdropX = anchorRect.left + alongPos;
        m_backdropY = anchorRect.bottom - marginPx - capsuleAcrossPx;
        break;
    case DockEdge::Top:
        m_backdropX = anchorRect.left + alongPos;
        m_backdropY = anchorRect.top + marginPx;
        break;
    case DockEdge::Left:
        m_backdropX = anchorRect.left + marginPx;
        m_backdropY = anchorRect.top + alongPos;
        break;
    default: // Right
        m_backdropX = anchorRect.right - marginPx - capsuleAcrossPx;
        m_backdropY = anchorRect.top + alongPos;
        break;
    }
    m_backdropW = vertical ? capsuleAcrossPx : capsuleAlongPx;
    m_backdropH = vertical ? capsuleAlongPx : capsuleAcrossPx;

    // Overlay：主轴容纳最大放大内容 + 两端余量，交叉轴 = 厚度 + 放大余量
    // 主轴长度按"全部图标放到最大"预留，但不能超出工作区（对齐 Lume：overlayWidth = min(..., workWidth)）
    int overlayAlongPx = std::max(
        static_cast<int>(std::lround((maxPossibleLength + padAlong * 2.0f) * m_dpiScale)) + alongRoomPx * 2,
        capsuleAlongPx + alongRoomPx * 2);
    overlayAlongPx = std::min(overlayAlongPx, std::max(anchorAlongPx, capsuleAlongPx));
    const int previewPx = static_cast<int>(std::lround(PreviewAcrossExtent() * m_dpiScale));
    const int overlayAcrossPx = capsuleAcrossPx + magnifyPx + previewPx;

    if (!vertical) {
        m_overlayW = overlayAlongPx;
        m_overlayH = overlayAcrossPx;
        m_overlayX = m_backdropX - (overlayAlongPx - capsuleAlongPx) / 2;
        m_overlayY = (m_edge == DockEdge::Bottom) ? (m_backdropY - magnifyPx - previewPx) : m_backdropY;
    } else {
        m_overlayW = overlayAcrossPx;
        m_overlayH = overlayAlongPx;
        m_overlayY = m_backdropY - (overlayAlongPx - capsuleAlongPx) / 2;
        m_overlayX = (m_edge == DockEdge::Left) ? m_backdropX : (m_backdropX - magnifyPx - previewPx);
    }

    // Overlay 局部 DIP 坐标系里的胶囊位置与图标排布
    const float overlayDipAlong = static_cast<float>(vertical ? m_overlayH : m_overlayW) / m_dpiScale;
    const float overlayDipAcross = static_cast<float>(vertical ? m_overlayW : m_overlayH) / m_dpiScale;

    m_capsuleAlongStart = (overlayDipAlong - along) * 0.5f;
    m_capsuleAcrossStart = (m_edge == DockEdge::Bottom || m_edge == DockEdge::Right)
        ? (overlayDipAcross - thickness)
        : 0.0f;

    const float acrossCenter = m_capsuleAcrossStart + thickness * 0.5f;
    // 放大与悬停抬升一律朝屏幕内侧（Bottom 向上、Top 向下、Left 向右、Right 向左）
    const float inwardY = (m_edge == DockEdge::Bottom) ? -1.0f : 1.0f;
    const float inwardX = (m_edge == DockEdge::Left) ? 1.0f : -1.0f;

    m_separatorXs.clear();
    float cursor = m_capsuleAlongStart + (along - contentLength) * 0.5f;
    // 外部拖放：在插入位置让出缝隙
    if (m_dropIndex == 0 && m_dropGap.value > 0.5f) {
        cursor += m_dropGap.value;
    }
    for (size_t i = 0; i < count; ++i) {
        if (i > 0) {
            if (static_cast<int>(i) == m_dropIndex && m_dropGap.value > 0.5f) {
                cursor += m_dropGap.value;
            }
            if (m_items[i].section != m_items[i - 1].section) {
                const float sepStep = m_separatorGap * layoutScale;
                m_separatorXs.push_back(cursor + sepStep * 0.5f);
                cursor += sepStep;
            } else {
                cursor += m_iconSpacing * layoutScale;
            }
        }
        const float scaledSize = effIcon * m_items[i].scale.value;
        m_items[i].drawSize = scaledSize;
        const float alongCenter = cursor + scaledSize * 0.5f;
        const float growOffset = (scaledSize - effIcon) * 0.5f;

        if (m_isDraggingIcon && static_cast<int>(i) == m_dragIndex) {
            // 拖拽中的图标跟随光标（横向用 X、纵向用 Y 作为主轴坐标）
            if (!vertical) {
                m_items[i].centerX = m_dragCursorDipX;
                m_items[i].centerY = acrossCenter + inwardY * (growOffset + 10.0f);
            } else {
                m_items[i].centerY = m_dragCursorDipX;
                m_items[i].centerX = acrossCenter + inwardX * (growOffset + 10.0f);
            }
        } else {
            const float inward = m_items[i].liftY.value + m_items[i].clickBounce.value;
            if (!vertical) {
                m_items[i].centerX = alongCenter;
                m_items[i].centerY = acrossCenter + inwardY * (growOffset + inward);
            } else {
                m_items[i].centerY = alongCenter;
                m_items[i].centerX = acrossCenter + inwardX * (growOffset + inward);
            }
        }
        // 单一数据源：写入包含鱼眼放大/抬升/拖拽偏移后的最终渲染矩形，供全部命中测试直接复用
        const float halfDraw = scaledSize * 0.5f;
        m_items[i].renderedRect = D2D1::RectF(
            m_items[i].centerX - halfDraw,
            m_items[i].centerY - halfDraw,
            m_items[i].centerX + halfDraw,
            m_items[i].centerY + halfDraw);
        cursor += scaledSize;
    }

    if (m_hoveredIndex >= 0 && static_cast<size_t>(m_hoveredIndex) < m_items.size()) {
        const auto& h = m_items[static_cast<size_t>(m_hoveredIndex)];
        m_tooltipText = h.name;
        if (!vertical) {
            m_tooltipAnchorX = h.centerX;
            m_tooltipAnchorY = h.centerY + inwardY * (h.drawSize * 0.5f + 10.0f);
        } else {
            m_tooltipAnchorX = h.centerX + inwardX * (h.drawSize * 0.5f + 10.0f);
            m_tooltipAnchorY = h.centerY;
        }
    }
}

void DockWindow::SyncWindowBounds() {
    if (!m_overlayHwnd) {
        return;
    }
    if (m_overlayX == m_lastOverlayX && m_overlayY == m_lastOverlayY &&
        m_overlayW == m_lastOverlayW && m_overlayH == m_lastOverlayH) {
        return;
    }
    m_lastOverlayX = m_overlayX;
    m_lastOverlayY = m_overlayY;
    m_lastOverlayW = m_overlayW;
    m_lastOverlayH = m_overlayH;

    m_allowElevate = true;
    // 贴边自动隐藏：沿交叉轴推出工作区，位移量取「到屏幕边缘的实际距离」
    float hiddenDist = 0.0f;
    if (IsVerticalEdge(m_edge)) {
        hiddenDist = (m_edge == DockEdge::Left)
            ? static_cast<float>(m_monitorArea.left - (m_overlayX + m_overlayW))
            : static_cast<float>(m_monitorArea.right - m_overlayX);
    } else {
        hiddenDist = (m_edge == DockEdge::Bottom)
            ? static_cast<float>(m_monitorArea.bottom - m_overlayY)
            : static_cast<float>(m_monitorArea.top - (m_overlayY + m_overlayH));
    }
    // 贴边自动隐藏：hiddenDist 本身已携带正确符号（Bottom/Right 为正，Top/Left 为负），直接按主/交叉轴平移
    const int hidePx = static_cast<int>(std::lround(m_hideShift.value * hiddenDist));
    const int shiftX = IsVerticalEdge(m_edge) ? hidePx : 0;
    const int shiftY = IsVerticalEdge(m_edge) ? 0 : hidePx;
    const int newX = m_overlayX + shiftX;
    const int newY = m_overlayY + shiftY;
    const int newW = m_overlayW;
    const int newH = m_overlayH;
    // 只有几何真的变了才 SetWindowPos。以前每帧无条件调用，DWM 每帧都要重排窗口，
    // 拖动时鼠标事件一密集就卡成一片。
    if (newX != m_lastSetX || newY != m_lastSetY ||
        newW != m_lastSetW || newH != m_lastSetH) {
        m_lastSetX = newX;
        m_lastSetY = newY;
        m_lastSetW = newW;
        m_lastSetH = newH;
        SetWindowPos(
            m_overlayHwnd,
            nullptr,
            newX,
            newY,
            newW,
            newH,
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        if (m_hitHwnd) {
            SetWindowPos(
                m_hitHwnd,
                nullptr,
                newX,
                newY,
                newW,
                newH,
                SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }

        m_renderer.Resize(
            static_cast<UINT>(std::max(newW, 1)),
            static_cast<UINT>(std::max(newH, 1)),
            m_dpiScale);
        SyncHitWindowRegion(true);
    }
    m_allowElevate = false;
}

void DockWindow::SyncHitWindowRegion(bool force) {
    if (!m_hitHwnd) {
        return;
    }
    const bool hidden = !m_isVisible || (m_hideShift.value > 0.96f);
    if (hidden) {
        if (IsWindowVisible(m_hitHwnd)) {
            ShowWindow(m_hitHwnd, SW_HIDE);
        }
        return;
    }
    if (!IsWindowVisible(m_hitHwnd)) {
        ShowWindow(m_hitHwnd, SW_SHOWNOACTIVATE);
    }

    const bool vertical = IsVerticalEdge(m_edge);
    const float along = m_capsuleWidth.value;
    const float thickness = m_capsuleThickness;
    // 预览小窗打开时严禁向上扩展 hoverPad，避免与预览小窗发生任何边界侵占
    const bool anyPreviewOpen = m_previewOpen || (m_ctx && m_ctx->Preview().IsVisible());
    const bool hoverExpanded = !anyPreviewOpen && (m_isHovering || m_isDragHovering);
    const float hoverPad = hoverExpanded ? (m_baseIconSize * (m_maxScale - 1.0f) + 14.0f) : 0.0f;

    RECT capPx{};
    if (!vertical) {
        const float topDip = (m_edge == DockEdge::Bottom) ? std::max(0.0f, m_capsuleAcrossStart - hoverPad) : m_capsuleAcrossStart;
        const float botDip = (m_edge == DockEdge::Top) ? (m_capsuleAcrossStart + thickness + hoverPad) : (m_capsuleAcrossStart + thickness);
        capPx.left = static_cast<LONG>(std::floor(m_capsuleAlongStart * m_dpiScale));
        capPx.top = static_cast<LONG>(std::floor(topDip * m_dpiScale));
        capPx.right = static_cast<LONG>(std::ceil((m_capsuleAlongStart + along) * m_dpiScale));
        capPx.bottom = static_cast<LONG>(std::ceil(botDip * m_dpiScale));
        // 严格消除 DockHit 与 StatusBarHit 底部 17px 重叠：DockHit 底边严格 <= StatusBar 顶边 - 2px
        if (m_edge == DockEdge::Bottom && m_ctx) {
            const int barTopPx = m_ctx->StatusBarTopPx();
            if (barTopPx > 0) {
                const LONG maxBot = static_cast<LONG>(barTopPx - 2 - m_overlayY);
                if (maxBot > capPx.top + 8 && capPx.bottom > maxBot) {
                    capPx.bottom = maxBot;
                }
            }
        }
    } else {
        const float leftDip = (m_edge == DockEdge::Right) ? std::max(0.0f, m_capsuleAcrossStart - hoverPad) : m_capsuleAcrossStart;
        const float rightDip = (m_edge == DockEdge::Left) ? (m_capsuleAcrossStart + thickness + hoverPad) : (m_capsuleAcrossStart + thickness);
        capPx.left = static_cast<LONG>(std::floor(leftDip * m_dpiScale));
        capPx.top = static_cast<LONG>(std::floor(m_capsuleAlongStart * m_dpiScale));
        capPx.right = static_cast<LONG>(std::ceil(rightDip * m_dpiScale));
        capPx.bottom = static_cast<LONG>(std::ceil((m_capsuleAlongStart + along) * m_dpiScale));
    }
    const int radPx = std::max(1, static_cast<int>(std::lround(m_capsuleRadius * m_dpiScale)));

    if (!force &&
        capPx.left == m_lastHitCapPx.left && capPx.top == m_lastHitCapPx.top &&
        capPx.right == m_lastHitCapPx.right && capPx.bottom == m_lastHitCapPx.bottom &&
        radPx == m_lastHitCapR && hoverExpanded == m_lastHitHoverExpanded) {
        return;
    }
    m_lastHitCapPx = capPx;
    m_lastHitCapR = radPx;
    m_lastHitHoverExpanded = hoverExpanded;

    HRGN rgn = CreateRoundRectRgn(capPx.left, capPx.top, capPx.right + 1, capPx.bottom + 1, radPx * 2, radPx * 2);
    if (rgn) {
        if (!SetWindowRgn(m_hitHwnd, rgn, TRUE)) {
            DeleteObject(rgn);
        }
    }
    if (m_overlayHwnd) {
        m_allowElevate = true;
        SetWindowPos(m_overlayHwnd, m_hitHwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        m_allowElevate = false;
    }
}

bool DockWindow::StepAndRender(float dt) {
    if (!m_isVisible && m_opacity.value <= 0.005f) {
        return false;
    }
    // 帧步长钳制（对齐 Lume）：避免掉帧时弹簧单帧爆炸
    dt = std::clamp(dt, 0.0005f, 0.05f);

    bool animating = false;
    for (auto& item : m_items) {
        if (item.scale.StepDamped(dt, kMagnifyOmega, kMagnifyZeta, 0.0005f)) {
            animating = true;
        }
        if (item.liftY.StepDamped(dt, kSlideOmega, kSlideZeta)) {
            animating = true;
        }
        if (item.clickBounce.Step(dt, 520.0f, 26.0f)) {
            animating = true;
        }
    }

    if (m_opacity.Step(dt, 300.0f, 32.0f)) {
        animating = true;
    }
    if (m_tooltipAlpha.Step(dt, 480.0f, 36.0f)) {
        animating = true;
    }

    UpdatePreview(dt);
    UpdateAutoHide(dt);
    if (m_dropGap.StepDamped(dt, 30.0f, 0.80f, 0.001f)) {
        animating = true;
    }
    if (m_hideShift.StepDamped(dt, 26.0f, 0.86f, 0.0008f)) {
        animating = true;
        m_lastOverlayW = 0;   // 位移变化需重新定位窗口
    }

    UpdateLayoutMetrics(false);
    if (m_capsuleWidth.StepDamped(dt, kSlideOmega, kSlideZeta)) {
        animating = true;
    }
    if (!animating && !m_dirty) {
        return false;
    }
    m_dirty = false;

    UpdateLayoutMetrics(false);
    SyncWindowBounds();

    const bool verticalLayout = IsVerticalEdge(m_edge);
    const float capsuleAlong = m_capsuleWidth.value;
    const float capsuleAcross = m_capsuleThickness;

    DockRenderState state{};
    {
        RECT dbg{};
        if (m_overlayHwnd && GetWindowRect(m_overlayHwnd, &dbg)) {
            static int s_winLog = 0;
            if (s_winLog < 3) {
                ++s_winLog;
                GlassBackdrop::LogGlassDiag(
                    L"WIN overlay=%dx%d@%d,%d real=%d,%d %dx%d acrossStart=%.1f alongStart=%.1f dpi=%.2f",
                    m_overlayW, m_overlayH, m_overlayX, m_overlayY,
                    static_cast<int>(dbg.left), static_cast<int>(dbg.top),
                    static_cast<int>(dbg.right - dbg.left), static_cast<int>(dbg.bottom - dbg.top),
                    static_cast<double>(m_capsuleAcrossStart), static_cast<double>(m_capsuleAlongStart),
                    static_cast<double>(m_dpiScale));
            }
        }
    }
    if (!verticalLayout) {
        state.capsuleRect = D2D1::RectF(
            m_capsuleAlongStart, m_capsuleAcrossStart,
            m_capsuleAlongStart + capsuleAlong, m_capsuleAcrossStart + capsuleAcross);
    } else {
        state.capsuleRect = D2D1::RectF(
            m_capsuleAcrossStart, m_capsuleAlongStart,
            m_capsuleAcrossStart + capsuleAcross, m_capsuleAlongStart + capsuleAlong);
    }
    state.vertical = verticalLayout;
    state.edge = static_cast<int>(m_edge);
    // 采样坐标必须与窗口实际屏幕位置严格同源：以前用 m_backdropX/Y 计算，
    // 与 SyncWindowBounds 用的坐标系不一致，错位 400~500px，玻璃就会采到壁纸
    // 的错误区域（浅色区表现成一片白块）。这里直接由窗口矩形 + 窗口内偏移推出。
    {
        RECT wr{};
        if (m_overlayHwnd && GetWindowRect(m_overlayHwnd, &wr)) {
            // 只传窗口原点；localRect 的窗口内偏移由 DrawLiquidGlassSurface 内部补齐
            state.capsuleScreenLeftPx = static_cast<float>(wr.left);
            state.capsuleScreenTopPx = static_cast<float>(wr.top);
        } else {
            state.capsuleScreenLeftPx = static_cast<float>(m_overlayX);
            state.capsuleScreenTopPx = static_cast<float>(m_overlayY);
        }
    }
    state.capsuleRadius = m_capsuleRadius;
    state.baseIconSize = m_baseIconSize * m_layoutIconScale;
    state.globalOpacity = m_opacity.value * m_userOpacity;
    state.isLightTheme = m_ctx ? m_ctx->CurrentThemePalette().isLight : m_isLightTheme;
    if (m_ctx) {
        const ThemePalette pal = m_ctx->CurrentThemePalette();
        state.themeSurfaceFill = pal.surfaceFill;
        state.themeAccent = pal.accent;
        state.themeTextPrimary = pal.textPrimary;
        state.themeHighlightTop = pal.innerHighlightTop;
    }
    state.isDragHovering = m_isDragHovering;
    state.reflection = m_reflection;
    state.reflectionRatio = m_reflectionRatio;
    state.separatorXs = m_separatorXs;
    state.tooltipText = m_tooltipText;
    state.tooltipAnchorX = m_tooltipAnchorX;
    state.tooltipAnchorY = m_tooltipAnchorY;
    state.tooltipAlpha = std::clamp(m_tooltipAlpha.value, 0.0f, 1.0f);
    state.icons.reserve(m_items.size());

    for (size_t i = 0; i < m_items.size(); ++i) {
        DockRenderIcon ri{};
        ri.bitmap = m_items[i].bitmap;
        ri.builtin = m_items[i].builtin;
        ri.centerX = m_items[i].centerX;
        ri.centerY = m_items[i].centerY;
        ri.drawSize = m_items[i].drawSize;
        ri.opacity = 1.0f;
        ri.isRunning = m_items[i].isRunning;
        ri.windowCount = m_items[i].windowCount;
        ri.isHovered = (static_cast<int>(i) == m_hoveredIndex);
        // Dock 栏保持纯净，不显示红点提醒（新消息提示统一在 Win 状态栏与预览卡片上呈现）
        m_items[i].isFlashing = false;
        ri.isFlashing = false;
        state.icons.push_back(ri);
    }

    state.previewAlpha = std::clamp(m_previewAlpha.value, 0.0f, 1.0f);
    state.previewHoverCard = m_previewHoverCard;
    if (!m_previewCards.empty()) {
        state.previewCards.reserve(m_previewCards.size());
        for (const auto& c : m_previewCards) {
            DockRenderState::PreviewCard pc{};
            pc.title = c.title;
            pc.idx = c.idx;
            state.previewCards.push_back(std::move(pc));
        }
    }

    HRESULT hr = m_renderer.Render(state);
    SyncHitWindowRegion();
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == D2DERR_RECREATE_TARGET) {
        if (m_ctx) {
            m_ctx->HandleDeviceLost();
        }
        return false;
    }

    return animating;
}

void DockWindow::SetVisibleForFullscreen(bool visible) {
    if (!m_overlayHwnd) {
        return;
    }
    m_isVisible = visible;
    if (!visible) {
        ClearHoverTargets();
        ShowWindow(m_overlayHwnd, SW_HIDE);
        if (m_hitHwnd) {
            ShowWindow(m_hitHwnd, SW_HIDE);
        }
        m_opacity.Snap(0.0f);
    } else {
        m_opacity.Snap(0.0f);
        m_opacity.target = 1.0f;
        ShowWindow(m_overlayHwnd, SW_SHOWNOACTIVATE);
        if (m_hitHwnd) {
            SyncHitWindowRegion(true);
            ShowWindow(m_hitHwnd, SW_SHOWNOACTIVATE);
        }
        EnsureTopmostOverDesktop();
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
    }
}

void DockWindow::EnsureTopmostOverDesktop() {
    if (!m_isVisible || !m_overlayHwnd) {
        return;
    }
    m_allowElevate = true;
    SetWindowPos(m_overlayHwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    if (m_hitHwnd) {
        SetWindowPos(m_hitHwnd, m_overlayHwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        SetWindowPos(m_overlayHwnd, m_hitHwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
    if (m_previewHwnd && IsWindowVisible(m_previewHwnd)) {
        SetWindowPos(m_previewHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
    m_allowElevate = false;
}

void DockWindow::RefreshTheme(bool isLightTheme) {
    m_isLightTheme = isLightTheme;
    m_dirty = true;
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

void DockWindow::RefreshDisplayGeometry() {
    if (!m_overlayHwnd) {
        return;
    }
    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hMon, &mi)) {
        m_workArea = mi.rcWork;
        m_monitorArea = mi.rcMonitor;
    }
    m_dpiScale = static_cast<float>(GetDpiForWindow(m_overlayHwnd)) / 96.0f;
    m_lastOverlayW = 0;
    m_lastOverlayH = 0;
    m_lastBackdropW = 0;
    m_lastBackdropH = 0;
    UpdateLayoutMetrics(true);
    SyncWindowBounds();
    EvaluateSmartHide();
    m_dirty = true;
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

void DockWindow::ApplyAppearanceConfig() {
    if (!m_ctx || !m_overlayHwnd) {
        return;
    }
    LoadAppearanceFromConfig();
    m_ctx->ApplyCaptureAffinity(m_overlayHwnd);
    m_lastOverlayW = 0;
    m_lastOverlayH = 0;
    m_lastBackdropW = 0;
    m_lastBackdropH = 0;
    UpdateLayoutMetrics(true);
    SyncWindowBounds();
    UpdateAutoHide(0.0f);
    EvaluateSmartHide();
    m_dirty = true;
    m_ctx->RequestFrame();
}

void DockWindow::ToggleSummon() {
    if (!m_ctx || !m_overlayHwnd) return;
    if (m_autoHide) {
        m_summoned = !m_summoned;
        m_leaveGraceMs = 0.0f;
        m_hideShift.target = m_summoned ? 0.0f : 1.0f;
        m_lastOverlayW = 0;
        m_dirty = true;
        m_ctx->RequestFrame();
    }
}

void DockWindow::OnDeviceLost() {
    ClosePreview();
    m_renderer.Shutdown();
}

void DockWindow::OnDeviceRestored() {
    if (!m_ctx || !m_overlayHwnd) {
        return;
    }
    m_renderer.Initialize(
        m_ctx->Graphics(),
        m_overlayHwnd,
        static_cast<UINT>(std::max(m_overlayW, 1)),
        static_cast<UINT>(std::max(m_overlayH, 1)),
        m_dpiScale);
}

void DockWindow::UpdateHoverTargets(float mouseDipX, float mouseDipY) {
    // 底部状态栏预览打开或防抖待弹出期间，彻底锁定挂起 Dock 悬停放大响应，
    // 鼠标从状态栏垂直上移进入预览窗穿过 Dock 时零误唤醒、零掉帧
    if (m_ctx && (m_ctx->Preview().IsVisible() || m_ctx->Preview().HasPendingShow()) &&
        m_ctx->Preview().CurrentOwner() != this) {
        if (m_isHovering || m_hoveredIndex >= 0) {
            m_isHovering = false;
            m_hoveredIndex = -1;
            m_tooltipAlpha.target = 0.0f;
            for (auto& item : m_items) {
                item.scale.target = 1.0f;
                item.liftY.target = 0.0f;
            }
            m_dirty = true;
            m_ctx->RequestFrame();
        }
        return;
    }
    if (!m_isHovering && m_callbacks.onHoverEntered) {
        m_callbacks.onHoverEntered();
    }
    m_isHovering = true;
    if (m_isDraggingIcon) {
        // 拖动期间锁定放大：否则其他图标跟着鼠标放大收缩，centerX 一直在变，
        // 换位判定就会来回抖，手感既卡又不准。
        for (auto& item : m_items) {
            if (item.scale.value != 1.0f) {
                item.scale.target = 1.0f;
            }
            item.liftY.target = 0.0f;
        }
        return;
    }
    m_hoveredIndex = HitTestIcon(mouseDipX, mouseDipY);
    m_tooltipAlpha.target = (m_hoveredIndex >= 0) ? 1.0f : 0.0f;

    // 四次衰减放大曲线（对齐 Lume）：相邻图标沿主轴联动，峰值随光标距离平滑过渡
    const bool vertical = IsVerticalEdge(m_edge);
    const float extraScale = std::max(0.001f, m_maxScale - 1.0f);

    for (auto& item : m_items) {
        const float distance = vertical ? (mouseDipY - item.centerY) : (mouseDipX - item.centerX);
        const float scale = MagnificationAt(distance);
        item.scale.target = scale;
        item.liftY.target = 10.0f * ((scale - 1.0f) / extraScale);
    }

    m_dirty = true;
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

void DockWindow::ClearHoverTargets() {
    m_isHovering = false;
    m_hoveredIndex = -1;
    m_previewIndex = -1;
    m_trackingMouse = false;
    m_tooltipAlpha.target = 0.0f;
    for (auto& item : m_items) {
        item.scale.target = 1.0f;
        item.liftY.target = 0.0f;
    }
    if (m_ctx) {
        m_ctx->Preview().RequestHideDelayed(this, 250);
    }
    m_dirty = true;
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

int DockWindow::HitTestIcon(float dipX, float dipY) const {
    // 单一数据源命中测试：严格基于每帧写入的 renderedRect，边界重叠时取距中心最近的图标
    int bestIdx = -1;
    float bestDistSq = 1e30f;
    constexpr float kPad = 3.0f;
    for (size_t i = 0; i < m_items.size(); ++i) {
        const D2D1_RECT_F& r = m_items[i].renderedRect;
        if (r.right <= r.left) {
            continue;
        }
        if (dipX >= r.left - kPad && dipX <= r.right + kPad &&
            dipY >= r.top - kPad && dipY <= r.bottom + kPad + 6.0f) {
            const float dx = dipX - m_items[i].centerX;
            const float dy = dipY - m_items[i].centerY;
            const float d2 = dx * dx + dy * dy;
            if (d2 < bestDistSq) {
                bestDistSq = d2;
                bestIdx = static_cast<int>(i);
            }
        }
    }
    return bestIdx;
}

bool DockWindow::IsPointInInteractiveArea(float dipX, float dipY) const {
    if (HitTestIcon(dipX, dipY) >= 0) {
        return true;
    }
    if (m_previewOpen && HitTestPreviewCard(dipX, dipY) >= 0) {
        return true;
    }
    const bool vertical = IsVerticalEdge(m_edge);
    const float along = m_capsuleWidth.value;
    const float thickness = m_capsuleThickness;
    if (!vertical) {
        return dipX >= m_capsuleAlongStart && dipX <= m_capsuleAlongStart + along &&
               dipY >= m_capsuleAcrossStart && dipY <= m_capsuleAcrossStart + thickness;
    }
    return dipY >= m_capsuleAlongStart && dipY <= m_capsuleAlongStart + along &&
           dipX >= m_capsuleAcrossStart && dipX <= m_capsuleAcrossStart + thickness;
}

// 会话列表几何：单列，每行 28 DIP，卡片宽 280
namespace {
constexpr float kPreviewRowH = 28.0f;
constexpr float kPreviewPadY = 8.0f;
}

// 只交换图标的身份字段，保留各自的弹簧/坐标状态，
// 否则整块 swap 会把 scale/liftY/centerX 一起搬走，导致换位瞬间乱跳。
static void SwapIconIdentity(DockIconViewModel& a, DockIconViewModel& b) {
    std::swap(a.name, b.name);
    std::swap(a.targetPath, b.targetPath);
    std::swap(a.groupKey, b.groupKey);
    std::swap(a.bitmap, b.bitmap);
    std::swap(a.builtin, b.builtin);
    std::swap(a.kind, b.kind);
    std::swap(a.configIndex, b.configIndex);
    std::swap(a.isRunning, b.isRunning);
    std::swap(a.isFlashing, b.isFlashing);
    std::swap(a.windowCount, b.windowCount);
}

float DockWindow::PreviewCardHeight(size_t count) const {
    if (count == 0) {
        return 0.0f;
    }
    return kPreviewPadY * 2.0f + kPreviewRowH * static_cast<float>(count);
}

float DockWindow::PreviewAcrossExtent() const {
    // 独立浮窗模式不再撑大 Dock Overlay 尺寸
    return 0.0f;
}

int DockWindow::HitTestPreviewCard(float dipX, float dipY) const {
    (void)dipX;
    (void)dipY;
    return -1;
}

void DockWindow::ClearPreviewCards() {
    for (auto& c : m_previewCards) {
        if (c.thumb) {
            DwmUnregisterThumbnail(c.thumb);
            c.thumb = nullptr;
        }
    }
    m_previewCards.clear();
}

void DockWindow::HideDockAeroPeek() {
    if (m_overlayHwnd) {
        KillTimer(m_overlayHwnd, kTimerDockPeekShow);
    }
    m_pendingPeekTargetHwnd = nullptr;
    m_peekTargetHwnd = nullptr;
    if (m_peekThumb) {
        DwmUnregisterThumbnail(m_peekThumb);
        m_peekThumb = nullptr;
    }
    if (m_peekD2d) {
        m_peekD2d->SetTarget(nullptr);
    }
    m_peekTargetBmp.Reset();
    m_peekDcompVisual.Reset();
    m_peekDcompTarget.Reset();
    m_peekSwapChain.Reset();
    m_peekD2d.Reset();
    if (m_peekHwnd) {
        DestroyWindow(m_peekHwnd);
        m_peekHwnd = nullptr;
    }
}

void DockWindow::ClosePreview() {
    if (m_overlayHwnd) {
        KillTimer(m_overlayHwnd, kTimerDockPreviewGuard);
        KillTimer(m_overlayHwnd, kTimerDockPeekShow);
    }
    HideDockAeroPeek();
    ClearPreviewCards();
    m_previewOpen = false;
    m_previewIndex = -1;
    m_previewHoverMs = 0.0f;
    m_previewLeaveMs = 0.0f;
    m_previewLeaveAt = 0;
    m_previewOpenedFgHwnd = nullptr;
    m_previewHoverCard = -1;
    m_previewHoverClose = -1;
    m_previewTrackingLeave = false;
    m_previewAlpha.Snap(0.0f);
    if (m_ctx) {
        m_ctx->Preview().CancelPendingShow(this);
        if (m_ctx->Preview().CurrentOwner() == this) {
            m_ctx->Preview().HideImmediate();
        }
    }
    m_previewPopupW = 0;
    m_previewPopupH = 0;
}

void DockWindow::StartPreview(int iconIndex) {
    if (!m_ctx || !m_overlayHwnd || iconIndex < 0 || static_cast<size_t>(iconIndex) >= m_items.size()) {
        return;
    }
    // 若底部状态栏预览正在显示，保持互斥，不互殴抢占
    if (m_ctx->Preview().IsVisible() && m_ctx->Preview().CurrentOwner() != this) {
        return;
    }
    const auto& item = m_items[static_cast<size_t>(iconIndex)];
    if (!item.isRunning || item.targetPath.empty()) {
        return;
    }

    wchar_t exeName[MAX_PATH]{};
    {
        const wchar_t* base = wcsrchr(item.targetPath.c_str(), L'\\');
        wcsncpy_s(exeName, base ? base + 1 : item.targetPath.c_str(), _TRUNCATE);
    }
    if (exeName[0] == 0) {
        return;
    }

    POINT iconPt{
        static_cast<LONG>(std::lround(item.centerX * m_dpiScale)),
        static_cast<LONG>(std::lround(item.centerY * m_dpiScale))
    };
    ClientToScreen(m_overlayHwnd, &iconPt);

    const bool vertical = IsVerticalEdge(m_edge);
    POINT capTL{
        static_cast<LONG>(std::lround((vertical ? m_capsuleAcrossStart : m_capsuleAlongStart) * m_dpiScale)),
        static_cast<LONG>(std::lround((vertical ? m_capsuleAlongStart : m_capsuleAcrossStart) * m_dpiScale))
    };
    ClientToScreen(m_overlayHwnd, &capTL);

    POINT trigTL{
        static_cast<LONG>(std::floor(item.renderedRect.left * m_dpiScale)),
        static_cast<LONG>(std::floor(item.renderedRect.top * m_dpiScale))
    };
    POINT trigBR{
        static_cast<LONG>(std::ceil(item.renderedRect.right * m_dpiScale)),
        static_cast<LONG>(std::ceil(item.renderedRect.bottom * m_dpiScale))
    };
    ClientToScreen(m_overlayHwnd, &trigTL);
    ClientToScreen(m_overlayHwnd, &trigBR);

    m_previewIndex = iconIndex;
    const uint64_t seq = ++(*m_previewReqSeq);
    auto reqSeq = m_previewReqSeq;
    HWND targetOverlay = m_overlayHwnd;
    std::wstring exeNameStr(exeName);
    std::wstring groupKeyStr = item.groupKey;
    std::wstring itemNameLower = item.name;
    std::transform(itemNameLower.begin(), itemNameLower.end(), itemNameLower.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(std::towlower(c));
    });
    auto* req = new PreviewRequest();
    req->owner = this;
    req->itemKey = L"dock:" + (!groupKeyStr.empty() ? groupKeyStr : item.targetPath);
    req->appPath = item.targetPath;
    req->fallbackTitle = item.name;
    req->anchorCenterX = iconPt.x;
    req->anchorTopY = capTL.y;
    req->triggerRect = RECT{ trigTL.x - 10, trigTL.y - 16, trigBR.x + 10, trigBR.y + 10 };
    req->monitorRect = m_monitorArea;
    req->dpiScale = m_dpiScale;
    req->isFlashing = false;
    req->onWindowClosed = [this](HWND) {
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
    };

    // 异步共享线程池枚举目标进程窗口（支持 PWA / AUMID 精准分组匹配，不再混入无关浏览器窗口）
    const bool posted = WorkerPool::Instance().Post([reqSeq, targetOverlay, seq, exeNameStr = std::move(exeNameStr),
                                                     groupKeyStr = std::move(groupKeyStr), itemNameLower = std::move(itemNameLower), req]() {
        struct EnumCtx {
            const wchar_t* exeName = nullptr;
            std::wstring groupKey;
            std::wstring nameLow;
            std::vector<HWND> found;
        };
        EnumCtx ec{};
        ec.exeName = exeNameStr.c_str();
        ec.groupKey = groupKeyStr;
        ec.nameLow = itemNameLower;
        EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<EnumCtx*>(lp);
            if (!IsWindowVisible(hwnd)) { return TRUE; }
            if (GetWindow(hwnd, GW_OWNER) != nullptr) { return TRUE; }
            if ((GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CHILD) != 0) { return TRUE; }
            if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0) { return TRUE; }
            BOOL cloaked = FALSE;
            if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) {
                return TRUE;
            }
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid == 0 || pid == GetCurrentProcessId()) { return TRUE; }
            HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!hProc) { return TRUE; }
            wchar_t path[MAX_PATH]{};
            DWORD sz = MAX_PATH;
            bool match = false;
            if (QueryFullProcessImageNameW(hProc, 0, path, &sz)) {
                const wchar_t* b = wcsrchr(path, L'\\');
                match = (b != nullptr && _wcsicmp(b + 1, c->exeName) == 0);
            }
            CloseHandle(hProc);
            if (!match) { return TRUE; }

            // 对 PWA（groupKey 为 pwa: 或 aumid:）按窗口属性存储精准过滤，避免匹配到普通浏览器窗口
            if (c->groupKey.rfind(L"pwa:", 0) == 0 || c->groupKey.rfind(L"aumid:", 0) == 0) {
                std::wstring aumidLow;
                Microsoft::WRL::ComPtr<IPropertyStore> ps;
                if (SUCCEEDED(SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(&ps))) && ps) {
                    PROPVARIANT pv;
                    PropVariantInit(&pv);
                    if (SUCCEEDED(ps->GetValue(PKEY_AppUserModel_ID, &pv))) {
                        if (pv.vt == VT_LPWSTR && pv.pwszVal) {
                            aumidLow = pv.pwszVal;
                            std::transform(aumidLow.begin(), aumidLow.end(), aumidLow.begin(), [](wchar_t ch) {
                                return static_cast<wchar_t>(std::towlower(ch));
                            });
                        }
                        PropVariantClear(&pv);
                    }
                }
                bool pwaMatched = false;
                if (c->groupKey.rfind(L"aumid:", 0) == 0) {
                    pwaMatched = (!aumidLow.empty() && (L"aumid:" + aumidLow) == c->groupKey);
                } else {
                    const size_t colon = c->groupKey.rfind(L':');
                    const std::wstring id = (colon != std::wstring::npos) ? c->groupKey.substr(colon + 1) : L"";
                    if (!id.empty() && aumidLow.find(id) != std::wstring::npos) {
                        pwaMatched = true;
                    } else if (!c->nameLow.empty()) {
                        wchar_t wt[256]{};
                        if (GetWindowTextW(hwnd, wt, 256) > 0) {
                            std::wstring wtl = wt;
                            std::transform(wtl.begin(), wtl.end(), wtl.begin(), [](wchar_t ch) {
                                return static_cast<wchar_t>(std::towlower(ch));
                            });
                            pwaMatched = (wtl.find(c->nameLow) != std::wstring::npos);
                        }
                    }
                }
                if (!pwaMatched) { return TRUE; }
            }

            wchar_t title[256]{};
            if (GetWindowTextW(hwnd, title, 256) > 0) {
                c->found.push_back(hwnd);
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ec));

        if (ec.found.empty() || !targetOverlay || !IsWindow(targetOverlay) ||
            reqSeq->load(std::memory_order_acquire) != seq) {
            delete req;
            return;
        }
        req->windows = std::move(ec.found);
        if (!PostMessageW(targetOverlay, kMsgDockPreviewReady, static_cast<WPARAM>(seq), reinterpret_cast<LPARAM>(req))) {
            delete req;
        }
    });
    if (!posted) {
        delete req;
    }
}

void DockWindow::RenderDockPreviewPopup() {
    if (!m_previewD2d || !m_previewSwapChain || !m_ctx || !m_previewHwnd) {
        return;
    }
    using Microsoft::WRL::ComPtr;
    const float wDip = static_cast<float>(m_previewPopupW) / m_dpiScale;
    const float hDip = static_cast<float>(m_previewPopupH) / m_dpiScale;

    if (!m_previewTitleFmt && m_ctx->Graphics().DWriteFactory()) {
        m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
            L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            11.0f, L"zh-CN", &m_previewTitleFmt);
        if (m_previewTitleFmt) {
            m_previewTitleFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            m_previewTitleFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            m_previewTitleFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{};
            trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
            ComPtr<IDWriteInlineObject> ellipsis;
            if (SUCCEEDED(m_ctx->Graphics().DWriteFactory()->CreateEllipsisTrimmingSign(m_previewTitleFmt.Get(), &ellipsis))) {
                m_previewTitleFmt->SetTrimming(&trim, ellipsis.Get());
            }
        }
    }

    RECT wr{};
    GetWindowRect(m_previewHwnd, &wr);
    const D2D1_RECT_F outer = D2D1::RectF(1.0f, 1.0f, wDip - 1.0f, hDip - 1.0f);
    const D2D1_ROUNDED_RECT outerRR = D2D1::RoundedRect(outer, 16.0f, 16.0f);

    m_previewD2d->BeginDraw();
    m_previewD2d->SetTransform(D2D1::Matrix3x2F::Identity());
    m_previewD2d->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    // 复用统一 DirectComposition 液态玻璃材质 + 低不透明度顶部高光渐变描边
    GlassBackdrop::DrawLiquidGlassSurface(
        m_previewD2d.Get(),
        m_ctx->Graphics().D2DFactory(),
        m_ctx->Graphics().BlurredWallpaper(),
        m_monitorArea,
        outer,
        16.0f,
        static_cast<float>(wr.left),
        static_cast<float>(wr.top),
        m_dpiScale,
        1.0f,
        m_isLightTheme,
        false);
    ComPtr<ID2D1SolidColorBrush> darkTint;
    if (SUCCEEDED(m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(0.05f, 0.07f, 0.11f, 0.52f), &darkTint))) {
        m_previewD2d->FillRoundedRectangle(outerRR, darkTint.Get());
    }

    ComPtr<ID2D1SolidColorBrush> whiteBr, cardBg, cardHoverBg, cardRim, cardHoverRim, closeHoverBg;
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.94f), &whiteBr);
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f), &cardBg);
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f), &cardHoverBg);
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.15f), &cardRim);
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.45f), &cardHoverRim);
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.28f, 0.25f, 0.85f), &closeHoverBg);

    for (int i = 0; i < static_cast<int>(m_previewCards.size()); ++i) {
        const auto& c = m_previewCards[static_cast<size_t>(i)];
        const bool hov = (i == m_previewHoverCard);
        const D2D1_ROUNDED_RECT crr = D2D1::RoundedRect(c.cardRect, 10.0f, 10.0f);
        if (hov ? cardHoverBg : cardBg) {
            m_previewD2d->FillRoundedRectangle(crr, (hov ? cardHoverBg : cardBg).Get());
        }
        if (hov ? cardHoverRim : cardRim) {
            m_previewD2d->DrawRoundedRectangle(crr, (hov ? cardHoverRim : cardRim).Get(), hov ? 1.15f : 0.85f);
        }
        if (m_previewTitleFmt && whiteBr) {
            const D2D1_RECT_F tr = D2D1::RectF(c.cardRect.left + 8.0f, c.cardRect.top + 3.0f, c.closeRect.left - 4.0f, c.cardRect.top + 23.0f);
            m_previewD2d->DrawTextW(c.title.c_str(), static_cast<UINT32>(c.title.size()),
                                    m_previewTitleFmt.Get(), tr, whiteBr.Get());
        }
        if (i == m_previewHoverClose && closeHoverBg) {
            m_previewD2d->FillRoundedRectangle(D2D1::RoundedRect(c.closeRect, 5.0f, 5.0f), closeHoverBg.Get());
        }
        if (whiteBr) {
            const float xcx = (c.closeRect.left + c.closeRect.right) * 0.5f;
            const float xcy = (c.closeRect.top + c.closeRect.bottom) * 0.5f;
            const float hr = 3.5f;
            m_previewD2d->DrawLine(D2D1::Point2F(xcx - hr, xcy - hr), D2D1::Point2F(xcx + hr, xcy + hr), whiteBr.Get(), 1.25f);
            m_previewD2d->DrawLine(D2D1::Point2F(xcx + hr, xcy - hr), D2D1::Point2F(xcx - hr, xcy + hr), whiteBr.Get(), 1.25f);
        }

        // topmost = FALSE 时底层 DComp 玻璃位于 DWM 实时缩略图之后：用 1% alpha 保持鼠标实心命中（绝不被背后应用抢占鼠标），同时让 60/120fps DWM 画面无遮挡实时合成
        if (c.thumbRect.right > c.thumbRect.left + 4.0f && c.thumbRect.bottom > c.thumbRect.top + 4.0f) {
            m_previewD2d->PushAxisAlignedClip(c.thumbRect, D2D1_ANTIALIAS_MODE_ALIASED);
            m_previewD2d->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.01f));
            m_previewD2d->PopAxisAlignedClip();
            if (cardRim) {
                m_previewD2d->DrawRectangle(c.thumbRect, cardRim.Get(), 0.75f);
            }
        }
    }

    if (SUCCEEDED(m_previewD2d->EndDraw())) {
        if (SUCCEEDED(m_previewSwapChain->Present(0, 0))) {
            if (IDCompositionDesktopDevice* dcomp = m_ctx->Graphics().DCompDevice()) {
                dcomp->Commit();
            }
        }
    }
}

LRESULT CALLBACK DockWindow::DockPeekWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }
    if (msg == WM_LBUTTONDOWN) {
        return 0;
    }
    if (msg == WM_NCHITTEST) {
        return HTTRANSPARENT;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void DockWindow::ShowDockAeroPeek(HWND targetHwnd) {
    if (!m_ctx || !targetHwnd || !IsWindow(targetHwnd)) {
        HideDockAeroPeek();
        return;
    }
    if (m_peekHwnd && m_peekTargetHwnd == targetHwnd && m_peekThumb) {
        return;
    }
    const int monW = m_monitorArea.right - m_monitorArea.left;
    const int monH = m_monitorArea.bottom - m_monitorArea.top;
    if (monW <= 0 || monH <= 0) {
        return;
    }

    if (m_peekThumb) {
        DwmUnregisterThumbnail(m_peekThumb);
        m_peekThumb = nullptr;
    }
    m_peekTargetHwnd = targetHwnd;

    if (!m_peekHwnd) {
        HINSTANCE hInst = m_ctx->Instance();
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &DockWindow::DockPeekWndProc;
        wc.hInstance = hInst;
        wc.lpszClassName = L"LiquidGlassDockPeek";
        RegisterClassExW(&wc);

        m_peekHwnd = CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
            L"LiquidGlassDockPeek", L"", WS_POPUP,
            m_monitorArea.left, m_monitorArea.top, monW, monH,
            nullptr, nullptr, hInst, this);
        if (!m_peekHwnd) {
            m_peekTargetHwnd = nullptr;
            return;
        }
        ApplyDockFramelessDwm(m_peekHwnd);

        auto& g = m_ctx->Graphics();
        Microsoft::WRL::ComPtr<IDXGISurface> surf;
        if (g.CreateD2DDeviceContext(m_peekD2d) &&
            g.CreateSwapChainForComposition(4, 4, m_peekSwapChain) &&
            SUCCEEDED(m_peekSwapChain->GetBuffer(0, IID_PPV_ARGS(&surf)))) {
            D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            if (SUCCEEDED(m_peekD2d->CreateBitmapFromDxgiSurface(surf.Get(), &props, &m_peekTargetBmp))) {
                m_peekD2d->SetTarget(m_peekTargetBmp.Get());
                m_peekD2d->BeginDraw();
                m_peekD2d->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.22f));
                if (SUCCEEDED(m_peekD2d->EndDraw())) {
                    m_peekSwapChain->Present(0, 0);
                }
            }
            if (IDCompositionDesktopDevice* dcomp = g.DCompDevice()) {
                Microsoft::WRL::ComPtr<IDCompositionScaleTransform> scaleXf;
                if (SUCCEEDED(dcomp->CreateTargetForHwnd(m_peekHwnd, FALSE, &m_peekDcompTarget)) &&
                    SUCCEEDED(dcomp->CreateVisual(&m_peekDcompVisual)) &&
                    SUCCEEDED(dcomp->CreateScaleTransform(&scaleXf))) {
                    scaleXf->SetScaleX(static_cast<float>(monW) / 4.0f);
                    scaleXf->SetScaleY(static_cast<float>(monH) / 4.0f);
                    m_peekDcompVisual->SetTransform(scaleXf.Get());
                    m_peekDcompVisual->SetContent(m_peekSwapChain.Get());
                    m_peekDcompTarget->SetRoot(m_peekDcompVisual.Get());
                    dcomp->Commit();
                }
            }
        }
    }

    RECT targetRc{};
    if (IsIconic(targetHwnd)) {
        WINDOWPLACEMENT wp{};
        wp.length = sizeof(wp);
        if (GetWindowPlacement(targetHwnd, &wp)) {
            targetRc = wp.rcNormalPosition;
            HMONITOR hm = MonitorFromWindow(targetHwnd, MONITOR_DEFAULTTOPRIMARY);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(hm, &mi)) {
                OffsetRect(&targetRc, mi.rcWork.left - mi.rcMonitor.left, mi.rcWork.top - mi.rcMonitor.top);
            }
        }
    } else if (FAILED(DwmGetWindowAttribute(targetHwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &targetRc, sizeof(targetRc)))) {
        GetWindowRect(targetHwnd, &targetRc);
    }
    if (targetRc.right <= targetRc.left || targetRc.bottom <= targetRc.top) {
        targetRc = m_monitorArea;
    }

    if (SUCCEEDED(DwmRegisterThumbnail(m_peekHwnd, targetHwnd, &m_peekThumb)) && m_peekThumb) {
        DWM_THUMBNAIL_PROPERTIES tp{};
        tp.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
        tp.rcDestination = RECT{
            targetRc.left - m_monitorArea.left,
            targetRc.top - m_monitorArea.top,
            targetRc.right - m_monitorArea.left,
            targetRc.bottom - m_monitorArea.top
        };
        tp.opacity = 255;
        tp.fVisible = TRUE;
        tp.fSourceClientAreaOnly = FALSE;
        DwmUpdateThumbnailProperties(m_peekThumb, &tp);
    }

    // 严格 Z 轴顺序：预览浮窗 > Dock碰撞窗 > Dock渲染窗 > 全屏预览层 > 普通窗口
    SetWindowPos(m_peekHwnd, HWND_TOPMOST, m_monitorArea.left, m_monitorArea.top, monW, monH,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (m_overlayHwnd) {
        m_allowElevate = true;
        SetWindowPos(m_overlayHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        m_allowElevate = false;
    }
    if (m_hitHwnd) {
        SetWindowPos(m_hitHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
    if (m_previewHwnd) {
        SetWindowPos(m_previewHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
}

LRESULT CALLBACK DockWindow::PreviewPopupWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    DockWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<DockWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<DockWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (!self) {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }
    if (msg == WM_LBUTTONDOWN) {
        return 0;
    }
    if (msg == WM_MOUSEMOVE) {
        self->m_previewLeaveAt = 0;
        if (!self->m_previewTrackingLeave) {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            TrackMouseEvent(&tme);
            self->m_previewTrackingLeave = true;
        }
        const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / self->m_dpiScale;
        const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / self->m_dpiScale;
        int hovCard = -1;
        int hovClose = -1;
        for (int i = 0; i < static_cast<int>(self->m_previewCards.size()); ++i) {
            const auto& c = self->m_previewCards[static_cast<size_t>(i)];
            if (xDip >= c.cardRect.left && xDip <= c.cardRect.right &&
                yDip >= c.cardRect.top && yDip <= c.cardRect.bottom) {
                hovCard = i;
                if (xDip >= c.closeRect.left && xDip <= c.closeRect.right &&
                    yDip >= c.closeRect.top && yDip <= c.closeRect.bottom) {
                    hovClose = i;
                }
                break;
            }
        }
        if (hovCard != self->m_previewHoverCard || hovClose != self->m_previewHoverClose) {
            self->m_previewHoverCard = hovCard;
            self->m_previewHoverClose = hovClose;
            self->RenderDockPreviewPopup();
            if (self->m_overlayHwnd) {
                KillTimer(self->m_overlayHwnd, kTimerDockPeekShow);
            }
            if (hovCard >= 0 && hovClose < 0 && hovCard < static_cast<int>(self->m_previewCards.size())) {
                HWND target = self->m_previewCards[static_cast<size_t>(hovCard)].window;
                self->m_pendingPeekTargetHwnd = target;
                if (self->m_peekHwnd && IsWindowVisible(self->m_peekHwnd)) {
                    self->ShowDockAeroPeek(target);
                } else if (self->m_overlayHwnd) {
                    SetTimer(self->m_overlayHwnd, kTimerDockPeekShow, 180, nullptr);
                }
            } else {
                self->m_pendingPeekTargetHwnd = nullptr;
                self->HideDockAeroPeek();
            }
        }
        return 0;
    }
    if (msg == WM_MOUSELEAVE) {
        self->m_previewTrackingLeave = false;
        self->m_previewHoverCard = -1;
        self->m_previewHoverClose = -1;
        self->HideDockAeroPeek();
        self->RenderDockPreviewPopup();
        return 0;
    }
    if (msg == WM_LBUTTONUP) {
        const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / self->m_dpiScale;
        const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / self->m_dpiScale;
        for (int i = 0; i < static_cast<int>(self->m_previewCards.size()); ++i) {
            const auto& c = self->m_previewCards[static_cast<size_t>(i)];
            if (xDip >= c.closeRect.left && xDip <= c.closeRect.right &&
                yDip >= c.closeRect.top && yDip <= c.closeRect.bottom) {
                HWND target = c.window;
                if (target && IsWindow(target)) {
                    PostMessageW(target, WM_CLOSE, 0, 0);
                }
                const int idx = self->m_previewIndex;
                self->ClosePreview();
                if (idx >= 0) {
                    self->StartPreview(idx);
                }
                return 0;
            }
            if (xDip >= c.cardRect.left && xDip <= c.cardRect.right &&
                yDip >= c.cardRect.top && yDip <= c.cardRect.bottom) {
                HWND target = c.window;
                self->ClosePreview();
                if (target && IsWindow(target)) {
                    WindowPreviewPopup::ForceActivateWindowAsync(target);
                }
                return 0;
            }
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void DockWindow::UpdatePreview(float /*dt*/) {
    if (!m_ctx) {
        return;
    }
    // 底部状态栏预览打开期间互斥：不触发 Dock 预览抢占
    if (m_ctx->Preview().IsVisible() && m_ctx->Preview().CurrentOwner() != this) {
        return;
    }
    const int hovered = m_hoveredIndex;

    if (m_isDraggingIcon) {
        ClosePreview();
        return;
    }

    if (hovered >= 0 && static_cast<size_t>(hovered) < m_items.size() &&
        m_items[static_cast<size_t>(hovered)].isRunning) {
        if (hovered != m_previewIndex) {
            StartPreview(hovered);
        }
    } else if (m_previewIndex >= 0) {
        m_previewIndex = -1;
        m_ctx->Preview().RequestHideDelayed(this, 250);
    }
}

void CALLBACK DockWindow::SmartHideWinEventProc(
    HWINEVENTHOOK /*hook*/,
    DWORD /*event*/,
    HWND hwnd,
    LONG idObject,
    LONG idChild,
    DWORD /*idEventThread*/,
    DWORD /*dwmsEventTime*/) {
    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF || !hwnd) {
        return;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId()) {
        return;
    }
    DockWindow* self = g_smartHideDockInstance;
    if (!self || !self->m_overlayHwnd) {
        return;
    }
    if (hwnd == self->m_overlayHwnd || hwnd == self->m_hitHwnd || hwnd == self->m_previewHwnd || hwnd == self->m_peekHwnd) {
        return;
    }
    if (!self->m_smartHideQueued.exchange(true, std::memory_order_acq_rel)) {
        PostMessageW(self->m_overlayHwnd, kMsgSmartHideRecheck, 0, 0);
    }
}

void DockWindow::InstallSmartHideHooks() {
    g_smartHideDockInstance = this;
    if (!m_hookSmartFg) {
        m_hookSmartFg = SetWinEventHook(
            EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
            nullptr, &DockWindow::SmartHideWinEventProc, 0, 0,
            WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    }
    if (!m_hookSmartMoveEnd) {
        m_hookSmartMoveEnd = SetWinEventHook(
            EVENT_SYSTEM_MOVESIZEEND, EVENT_SYSTEM_MOVESIZEEND,
            nullptr, &DockWindow::SmartHideWinEventProc, 0, 0,
            WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    }
    if (!m_hookSmartLoc) {
        m_hookSmartLoc = SetWinEventHook(
            EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE,
            nullptr, &DockWindow::SmartHideWinEventProc, 0, 0,
            WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    }
}

void DockWindow::UninstallSmartHideHooks() {
    if (m_hookSmartFg) { UnhookWinEvent(m_hookSmartFg); m_hookSmartFg = nullptr; }
    if (m_hookSmartMoveEnd) { UnhookWinEvent(m_hookSmartMoveEnd); m_hookSmartMoveEnd = nullptr; }
    if (m_hookSmartLoc) { UnhookWinEvent(m_hookSmartLoc); m_hookSmartLoc = nullptr; }
    if (g_smartHideDockInstance == this) {
        g_smartHideDockInstance = nullptr;
    }
}

void DockWindow::EvaluateSmartHide() {
    m_smartHideQueued.store(false, std::memory_order_release);
    if (!m_overlayHwnd || m_autoHide || !m_isVisible || m_externalDragLocked) {
        return;
    }

    const LONG safeH = static_cast<LONG>(std::lround((m_capsuleThickness + m_bottomHeadroom + 8.0f) * m_dpiScale));
    const DWORD selfPid = GetCurrentProcessId();

    struct OverlapCtx {
        RECT mon;
        DockEdge edge;
        LONG safeH;
        DWORD selfPid;
        bool obstructed;
    } octx{ m_monitorArea, m_edge, safeH, selfPid, false };

    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<OverlapCtx*>(lp);
        if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;
        if (GetWindow(hwnd, GW_OWNER) != nullptr) return TRUE;
        const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if ((ex & WS_EX_TOOLWINDOW) != 0) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == 0 || pid == c->selfPid) return TRUE;
        BOOL cloaked = FALSE;
        if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return TRUE;
        wchar_t cls[64]{};
        if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) > 0) {
            if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
                wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
                wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0) {
                return TRUE;
            }
        }
        RECT rc{};
        if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
            if (!GetWindowRect(hwnd, &rc)) return TRUE;
        }
        if (rc.right <= rc.left || rc.bottom <= rc.top) return TRUE;
        if (rc.right <= c->mon.left || rc.left >= c->mon.right ||
            rc.bottom <= c->mon.top || rc.top >= c->mon.bottom) return TRUE;

        bool overlaps = IsZoomed(hwnd) != FALSE;
        if (!overlaps) {
            switch (c->edge) {
            case DockEdge::Bottom: overlaps = rc.bottom > (c->mon.bottom - c->safeH); break;
            case DockEdge::Top:    overlaps = rc.top < (c->mon.top + c->safeH); break;
            case DockEdge::Left:   overlaps = rc.left < (c->mon.left + c->safeH); break;
            default:               overlaps = rc.right > (c->mon.right - c->safeH); break;
            }
        }
        if (overlaps) {
            c->obstructed = true;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&octx));

    const bool prev = m_smartObstructed;
    m_smartObstructed = octx.obstructed;

    if (m_smartObstructed) {
        if (!m_smartSummoned && !m_previewOpen && !m_isDraggingIcon) {
            if (m_hideShift.target < 0.5f) {
                m_hideShift.target = 1.0f;
                m_lastOverlayW = 0;
                m_dirty = true;
                if (m_ctx) m_ctx->RequestFrame();
            }
            // 无点击拦截窗口：用极轻量 90ms GetCursorPos 检测底边触碰，绝不吞噬截图底部“确定”按钮点击
            SetTimer(m_overlayHwnd, kTimerSmartEdgePoll, 90, nullptr);
        }
    } else if (prev || m_hideShift.target > 0.5f) {
        m_smartSummoned = false;
        m_smartLeaveAt = 0;
        m_edgeTouchAt = 0;
        KillTimer(m_overlayHwnd, kTimerSmartEdgePoll);
        KillTimer(m_overlayHwnd, kTimerSmartLeave);
        m_hideShift.target = 0.0f;
        m_lastOverlayW = 0;
        m_dirty = true;
        if (m_ctx) m_ctx->RequestFrame();
    }
}

void DockWindow::UpdateAutoHide(float dt) {
    if (!m_ctx) {
        return;
    }
    const bool want = m_ctx->ConfigMgr().Config().dockAutoHide != 0;
    if (want != m_autoHide) {
        m_autoHide = want;
        m_summoned = !want;
        m_leaveGraceMs = 0.0f;
        m_hideShift.target = want ? 1.0f : 0.0f;
        if (!want) {
            m_hideShift.value = 0.0f;
            m_hideShift.velocity = 0.0f;
            if (m_overlayHwnd) KillTimer(m_overlayHwnd, kTimerAutoHidePoll);
        } else if (m_overlayHwnd) {
            // 关键修复：隐藏后 VSync 休眠时必须有轻量边缘唤醒定时器，杜绝 dockAutoHide 永久消失死锁
            SetTimer(m_overlayHwnd, kTimerAutoHidePoll, 90, nullptr);
        }
        m_lastOverlayW = 0;
        m_dirty = true;
        m_ctx->RequestFrame();
    }
    if (!m_autoHide) {
        return;
    }
    if (m_overlayHwnd) {
        SetTimer(m_overlayHwnd, kTimerAutoHidePoll, 90, nullptr);
    }

    POINT pt{};
    if (!GetCursorPos(&pt)) {
        return;
    }
    constexpr LONG kEdgePx = 3;
    const bool inH = (pt.x >= m_monitorArea.left && pt.x <= m_monitorArea.right);
    const bool inV = (pt.y >= m_monitorArea.top && pt.y <= m_monitorArea.bottom);
    bool atEdge = false;
    switch (m_edge) {
    case DockEdge::Bottom: atEdge = inH && pt.y >= m_monitorArea.bottom - kEdgePx; break;
    case DockEdge::Top:    atEdge = inH && pt.y <= m_monitorArea.top + kEdgePx; break;
    case DockEdge::Left:   atEdge = inV && pt.x <= m_monitorArea.left + kEdgePx; break;
    default:               atEdge = inV && pt.x >= m_monitorArea.right - kEdgePx; break;
    }

    if (atEdge) {
        m_leaveGraceMs = 0.0f;
        if (!m_summoned) {
            m_summoned = true;
            m_hideShift.target = 0.0f;
            m_lastOverlayW = 0;
            m_dirty = true;
            m_ctx->RequestFrame();
        }
    } else if (m_summoned) {
        const bool overDock = m_isHovering || m_previewOpen ||
                              (m_pressIndex >= 0) || m_isDraggingIcon || m_externalDragLocked;
        if (overDock) {
            m_leaveGraceMs = 0.0f;
        } else {
            m_leaveGraceMs += dt * 1000.0f;
            if (m_leaveGraceMs >= 400.0f) {
                m_summoned = false;
                m_hideShift.target = 1.0f;
                m_lastOverlayW = 0;
                m_dirty = true;
                m_ctx->RequestFrame();
            }
        }
    }
}

void DockWindow::ShowIconContextMenu(int index, POINT screenPt) {
    HMENU hMenu = CreatePopupMenu();
    if (!hMenu) {
        return;
    }

    const bool hasIcon = (index >= 0 && static_cast<size_t>(index) < m_items.size());
    if (hasIcon) {
        const size_t uidx = static_cast<size_t>(index);
        const auto kind = m_items[uidx].kind;
        const bool isVert = IsVerticalEdge(m_edge);
        const wchar_t* movePrevLabel = isVert ? L"向上移动" : L"向左移动";
        const wchar_t* moveNextLabel = isVert ? L"向下移动" : L"向右移动";
        if (kind == DockItemKind::RecycleBin) {
            AppendMenuW(hMenu, MF_STRING, kMenuIdOpenRecycle, L"打开回收站");
            AppendMenuW(hMenu, MF_STRING, kMenuIdEmptyRecycle, L"清空回收站");
            AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(hMenu, MF_STRING, kMenuIdUnpin, L"从 Dock 移除");
        } else if (kind == DockItemKind::Launchpad || kind == DockItemKind::Settings || kind == DockItemKind::ControlCenter) {
            AppendMenuW(hMenu, MF_STRING, kMenuIdLaunchNew, L"打开");
            AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(hMenu, MF_STRING, kMenuIdUnpin, L"从 Dock 移除");
        } else if (kind == DockItemKind::PinnedFolder) {
            AppendMenuW(hMenu, MF_STRING, kMenuIdLaunchNew, L"打开文件夹");
            AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(hMenu, MF_STRING, kMenuIdMoveLeft, movePrevLabel);
            AppendMenuW(hMenu, MF_STRING, kMenuIdMoveRight, moveNextLabel);
            AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(hMenu, MF_STRING, kMenuIdUnpin, L"从 Dock 移除");
        } else if (kind == DockItemKind::RunningApp) {
            AppendMenuW(hMenu, MF_STRING, kMenuIdLaunchNew, L"打开新实例");
            AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(hMenu, MF_STRING, kMenuIdPinToDock, L"固定到 Dock");
            AppendMenuW(hMenu, MF_STRING, kMenuIdUnpin, L"从 Dock 移除");
        } else {
            AppendMenuW(hMenu, MF_STRING, kMenuIdLaunchNew, L"打开新实例");
            AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(hMenu, MF_STRING, kMenuIdMoveLeft, movePrevLabel);
            AppendMenuW(hMenu, MF_STRING, kMenuIdMoveRight, moveNextLabel);
            AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(hMenu, MF_STRING, kMenuIdUnpin, L"从 Dock 移除");
        }
        AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    }

    AppendMenuW(hMenu, MF_STRING, kMenuIdAddApp, L"添加应用到 Dock...");
    AppendMenuW(hMenu, MF_STRING, kMenuIdAddFolder, L"添加文件夹到 Dock...");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, kMenuIdSaveDockLayout, L"保存 Dock 布局");

    if (m_ctx) {
        const auto& cfg = m_ctx->ConfigMgr().Config();
        if (!cfg.dockShowLaunchpad || !cfg.dockShowSettings || !cfg.dockShowControlCenter || !cfg.dockShowRecycleBin) {
            AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(hMenu, MF_STRING, kMenuIdRestoreBuiltins, L"恢复隐藏的内置图标");
        }
    }

    if (m_ctx) {
        m_ctx->NotifyTransientPopupOpened(this);
    }
    SetForegroundWindow(m_overlayHwnd);
    UINT cmd = TrackPopupMenuEx(
        hMenu,
        TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
        screenPt.x,
        screenPt.y,
        m_overlayHwnd,
        nullptr);
    PostMessageW(m_overlayHwnd, WM_NULL, 0, 0);
    DestroyMenu(hMenu);

    if (cmd == kMenuIdSaveDockLayout && m_ctx) {
        m_ctx->ConfigMgr().Save();
        m_tooltipText = L"Dock 布局已保存";
        m_tooltipAnchorX = m_capsuleAlongStart + m_capsuleWidth.value * 0.5f;
        m_tooltipAnchorY = m_capsuleAcrossStart - 16.0f;
        m_tooltipAlpha.Snap(1.0f);
        m_tooltipAlpha.target = 0.0f;
        m_dirty = true;
        m_ctx->RequestFrame();
        return;
    }
    if (cmd == kMenuIdAddApp && m_callbacks.onAddAppDialog) {
        m_callbacks.onAddAppDialog();
        return;
    }
    if (cmd == kMenuIdAddFolder && m_callbacks.onAddFolderDialog) {
        m_callbacks.onAddFolderDialog();
        return;
    }
    if (cmd == kMenuIdRestoreBuiltins && m_callbacks.onRestoreBuiltins) {
        m_callbacks.onRestoreBuiltins();
        return;
    }
    if (!hasIcon) {
        return;
    }
    const size_t uidx = static_cast<size_t>(index);
    if (cmd == kMenuIdLaunchNew && m_callbacks.onIconActivated) {
        m_callbacks.onIconActivated(uidx, true);
    } else if (cmd == kMenuIdUnpin && m_callbacks.onIconUnpinned) {
        m_callbacks.onIconUnpinned(uidx);
    } else if (cmd == kMenuIdPinToDock && m_callbacks.onIconPinned) {
        m_callbacks.onIconPinned(uidx);
    } else if (cmd == kMenuIdMoveLeft && m_callbacks.onMoveIcon) {
        m_callbacks.onMoveIcon(uidx, true);
    } else if (cmd == kMenuIdMoveRight && m_callbacks.onMoveIcon) {
        m_callbacks.onMoveIcon(uidx, false);
    } else if (cmd == kMenuIdOpenRecycle && m_callbacks.onIconActivated) {
        m_callbacks.onIconActivated(uidx, false);
    } else if (cmd == kMenuIdEmptyRecycle && m_callbacks.onEmptyRecycleBin) {
        m_callbacks.onEmptyRecycleBin();
    }
}

LRESULT CALLBACK DockWindow::BackdropWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    return GlassBackdrop::HandleBackdropMessage(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK DockWindow::OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    DockWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<DockWindow*>(cs->lpCreateParams);
        if (self) {
            self->m_overlayHwnd = hwnd;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<DockWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self) {
        return self->HandleOverlayMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK DockWindow::HitWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    DockWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<DockWindow*>(cs->lpCreateParams);
        if (self) {
            self->m_hitHwnd = hwnd;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<DockWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self) {
        auto remapMouseLParam = [&](LPARAM lp) -> LPARAM {
            if (!self->m_overlayHwnd) return lp;
            POINT sp{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ClientToScreen(hwnd, &sp);
            ScreenToClient(self->m_overlayHwnd, &sp);
            return MAKELPARAM(static_cast<short>(sp.x), static_cast<short>(sp.y));
        };
        switch (msg) {
        case WM_NCHITTEST:
            return HTCLIENT;
        case WM_ERASEBKGND: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            FillRect(hdc, &rc, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            return 1;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            FillRect(hdc, &ps.rcPaint, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_LBUTTONDOWN: {
            const LPARAM mapped = remapMouseLParam(lParam);
            ClickAuditLog::Instance().Log("HIT", "DockHit WM_LBUTTONDOWN pt=(%d,%d) cap=0x%p",
                                          GET_X_LPARAM(mapped), GET_Y_LPARAM(mapped), static_cast<void*>(GetCapture()));
            return self->HandleOverlayMessage(msg, wParam, mapped);
        }
        case WM_MOUSEMOVE: {
            const LPARAM mapped = remapMouseLParam(lParam);
            if (!self->m_trackingMouse) {
                ClickAuditLog::Instance().Log("HIT", "DockHit WM_MOUSEMOVE enter pt=(%d,%d)",
                                              GET_X_LPARAM(mapped), GET_Y_LPARAM(mapped));
            }
            return self->HandleOverlayMessage(msg, wParam, mapped);
        }
        case WM_LBUTTONUP:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
            return self->HandleOverlayMessage(msg, wParam, remapMouseLParam(lParam));
        case WM_CONTEXTMENU:
        case WM_MOUSELEAVE:
        case WM_CANCELMODE:
        case WM_KILLFOCUS:
        case WM_CAPTURECHANGED:
        case WM_DROPFILES:
            return self->HandleOverlayMessage(msg, wParam, lParam);
        default:
            break;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT DockWindow::HandleOverlayMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_WINDOWPOSCHANGING: {
        auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
        if (wp && !m_allowElevate) {
            wp->flags |= SWP_NOZORDER;
        }
        return 0;
    }

    case WM_NCHITTEST:
        // 纯渲染窗永远穿透，交互全部由上层 DockHitHwnd 接收
        return HTTRANSPARENT;

    case WM_LBUTTONDOWN: {
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        m_dragCommitted = false;
        m_pressDipX = dipX;
        m_pressDipY = dipY;
        int idx = HitTestIcon(dipX, dipY);
        if (idx >= 0 && static_cast<size_t>(idx) < m_items.size()) {
            const auto kind = m_items[static_cast<size_t>(idx)].kind;
            const bool draggable = (kind == DockItemKind::PinnedApp ||
                                    kind == DockItemKind::PinnedFolder ||
                                    kind == DockItemKind::RunningApp);
            if (draggable) {
                m_pressIndex = idx;
                m_isDraggingIcon = false;
                m_dragRemoving = false;
                m_dragIndex = -1;
                m_dragOrderDirty = false;
                // 普通点击绝不调用 SetCapture；仅确认进入拖拽后再按需捕获
            }
        }
        return 0;
    }

    case WM_MOUSEMOVE: {
        if (!m_trackingMouse) {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = m_hitHwnd ? m_hitHwnd : m_overlayHwnd;
            TrackMouseEvent(&tme);
            m_trackingMouse = true;
        }
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        m_mouseDipX = dipX;
        m_mouseDipY = dipY;

        if (m_pressIndex >= 0 && (wParam & MK_LBUTTON) != 0) {
            const bool vEdge = IsVerticalEdge(m_edge);
            const float primaryNow = vEdge ? dipY : dipX;
            const float dxPress = dipX - m_pressDipX;
            const float dyPress = dipY - m_pressDipY;
            // 任意方向位移 >= 4 DIP 即锁定为拖拽态（m_dragCommitted），松手绝不误触发打开应用
            if (!m_isDraggingIcon && (dxPress * dxPress + dyPress * dyPress >= 16.0f)) {
                m_isDraggingIcon = true;
                m_dragCommitted = true;
                m_dragIndex = m_pressIndex;
                m_dragRemoving = false;
                m_tooltipAlpha.target = 0.0f;
                ClosePreview();
                SetCapture(m_hitHwnd ? m_hitHwnd : m_overlayHwnd);
            }
            if (m_isDraggingIcon && m_dragIndex >= 0 && static_cast<size_t>(m_dragIndex) < m_items.size()) {
                m_dragCursorDipX = primaryNow;
                const auto dragKind = m_items[static_cast<size_t>(m_dragIndex)].kind;

                // 修复原横向停靠 along/across 坐标写反导致拖拽超过 1 格即误判移除区的问题
                {
                    const float capL = vEdge ? m_capsuleAcrossStart : m_capsuleAlongStart;
                    const float capT = vEdge ? m_capsuleAlongStart : m_capsuleAcrossStart;
                    const float capR = capL + (vEdge ? m_capsuleThickness : m_capsuleWidth.value);
                    const float capB = capT + (vEdge ? m_capsuleWidth.value : m_capsuleThickness);
                    const float outX = std::max({ 0.0f, capL - dipX, dipX - capR });
                    const float outY = std::max({ 0.0f, capT - dipY, dipY - capB });
                    // 仅沿垂直于胶囊方向拉出 42 DIP 之外才触发"松手移除"，横向沿胶囊自由拖动永不误判
                    const float crossOut = vEdge ? outX : outY;
                    m_dragRemoving = (crossOut > 42.0f);
                }

                // 允许应用区内 PinnedApp 与 RunningApp 自由互通跨多槽连续交换（while 循环防快拖漏槽）
                auto canSwapKinds = [](DockItemKind a, DockItemKind b) {
                    if (a == b) return true;
                    const bool aApp = (a == DockItemKind::PinnedApp || a == DockItemKind::RunningApp);
                    const bool bApp = (b == DockItemKind::PinnedApp || b == DockItemKind::RunningApp);
                    return aApp && bApp;
                };
                if (!m_dragRemoving) {
                    while (m_dragIndex > 0 &&
                           canSwapKinds(m_items[static_cast<size_t>(m_dragIndex - 1)].kind, dragKind) &&
                           primaryNow < (vEdge ? m_items[static_cast<size_t>(m_dragIndex - 1)].centerY
                                               : m_items[static_cast<size_t>(m_dragIndex - 1)].centerX)) {
                        const size_t fromIdx = static_cast<size_t>(m_dragIndex);
                        const size_t toIdx = fromIdx - 1;
                        SwapIconIdentity(m_items[fromIdx], m_items[toIdx]);
                        m_dragIndex = static_cast<int>(toIdx);
                        m_dragOrderDirty = true;
                        m_dirty = true;
                    }
                    while (static_cast<size_t>(m_dragIndex + 1) < m_items.size() &&
                           canSwapKinds(m_items[static_cast<size_t>(m_dragIndex + 1)].kind, dragKind) &&
                           primaryNow > (vEdge ? m_items[static_cast<size_t>(m_dragIndex + 1)].centerY
                                               : m_items[static_cast<size_t>(m_dragIndex + 1)].centerX)) {
                        const size_t fromIdx = static_cast<size_t>(m_dragIndex);
                        const size_t toIdx = fromIdx + 1;
                        SwapIconIdentity(m_items[fromIdx], m_items[toIdx]);
                        m_dragIndex = static_cast<int>(toIdx);
                        m_dragOrderDirty = true;
                        m_dirty = true;
                    }
                }
                for (size_t i = 0; i < m_items.size(); ++i) {
                    const bool dragged = (static_cast<int>(i) == m_dragIndex);
                    m_items[i].scale.target = dragged ? (m_dragRemoving ? 0.92f : 1.12f) : 1.0f;
                    m_items[i].liftY.target = dragged ? (m_dragRemoving ? 0.0f : -12.0f) : 0.0f;
                }
                if (m_dragRemoving) {
                    m_tooltipText = m_items[static_cast<size_t>(m_dragIndex)].name + L"  ·  松手移除";
                    m_tooltipAnchorX = dipX;
                    m_tooltipAnchorY = dipY - 26.0f;
                    m_tooltipAlpha.target = 1.0f;
                } else {
                    m_tooltipAlpha.target = 0.0f;
                }
                m_dirty = true;
                if (m_ctx) {
                    m_ctx->RequestFrame();
                }
                return 0;
            }
        }
        UpdateHoverTargets(dipX, dipY);
        if (m_previewOpen) {
            m_previewHoverCard = HitTestPreviewCard(dipX, dipY);
            m_dirty = true;
            if (m_ctx) { m_ctx->RequestFrame(); }
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        if (!m_isDraggingIcon) {
            ClearHoverTargets();
        }
        return 0;

    case WM_CANCELMODE:
    case WM_KILLFOCUS:
    case WM_CAPTURECHANGED: {
        HWND cap = GetCapture();
        if (cap && (cap == m_hitHwnd || cap == m_overlayHwnd)) {
            ReleaseCapture();
        }
        if (m_isDraggingIcon && m_dragOrderDirty && m_callbacks.onReorderCommitted) {
            m_callbacks.onReorderCommitted();
        }
        m_pressIndex = -1;
        m_isDraggingIcon = false;
        m_dragRemoving = false;
        m_dragOrderDirty = false;
        m_dragIndex = -1;
        // 保留 m_dragCommitted，防止 Capture 中断后紧跟的 WM_LBUTTONUP 误启动应用
        return 0;
    }

    case WM_LBUTTONUP: {
        HWND cap = GetCapture();
        if (cap && (cap == m_hitHwnd || cap == m_overlayHwnd)) {
            ReleaseCapture();
        }
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        const float upDx = dipX - m_pressDipX;
        const float upDy = dipY - m_pressDipY;
        const bool movedBeyondThreshold = (upDx * upDx + upDy * upDy >= 16.0f);

        // 强状态锁：只要发生过拖动（m_isDraggingIcon / m_dragCommitted / 位移 >= 4 DIP），松手绝不打开应用
        if (m_isDraggingIcon || m_dragCommitted || (m_pressIndex >= 0 && movedBeyondThreshold)) {
            const int removedIdx = m_dragIndex;
            const bool doRemove = m_isDraggingIcon && m_dragRemoving;
            const bool orderDirty = m_dragOrderDirty;
            m_isDraggingIcon = false;
            m_dragCommitted = false;
            m_dragRemoving = false;
            m_dragIndex = -1;
            m_pressIndex = -1;
            m_dragOrderDirty = false;
            m_tooltipAlpha.target = 0.0f;
            for (auto& item : m_items) {
                item.scale.target = 1.0f;
                item.liftY.target = 0.0f;
            }
            if (doRemove && removedIdx >= 0 && m_callbacks.onIconUnpinned) {
                m_callbacks.onIconUnpinned(static_cast<size_t>(removedIdx));
            } else if (orderDirty && m_callbacks.onReorderCommitted) {
                m_callbacks.onReorderCommitted();
            }
            m_dirty = true;
            if (m_ctx) {
                m_ctx->RequestFrame();
            }
            return 0;
        }
        m_pressIndex = -1;
        m_dragCommitted = false;

        // 预览卡片：点击直接聚焦对应窗口
        if (m_previewOpen) {
            const int cardIdx = HitTestPreviewCard(dipX, dipY);
            if (cardIdx >= 0 && static_cast<size_t>(cardIdx) < m_previewCards.size()) {
                HWND target = m_previewCards[static_cast<size_t>(cardIdx)].window;
                if (IsWindow(target)) {
                    WindowPreviewPopup::ForceActivateWindowAsync(target);
                }
                ClosePreview();
                m_dirty = true;
                if (m_ctx) { m_ctx->RequestFrame(); }
                return 0;
            }
        }
        int idx = HitTestIcon(dipX, dipY);
        // 点在胶囊空白处或卡片外：直接收起会话列表，避免"展开了点不掉"
        if (m_previewOpen && idx < 0) {
            ClosePreview();
            m_dirty = true;
            if (m_ctx) { m_ctx->RequestFrame(); }
            return 0;
        }
        if (idx >= 0 && static_cast<size_t>(idx) < m_items.size()) {
            m_items[static_cast<size_t>(idx)].clickBounce.velocity = -180.0f;
            if (m_ctx) {
                m_ctx->RequestFrame();
            }
            if (m_callbacks.onIconActivated) {
                m_callbacks.onIconActivated(static_cast<size_t>(idx), false);
            }
        }
        return 0;
    }

    case WM_RBUTTONUP: {
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        int idx = HitTestIcon(dipX, dipY);
        if (idx >= 0 || IsPointInInteractiveArea(dipX, dipY)) {
            POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ClientToScreen(m_overlayHwnd, &pt);
            ShowIconContextMenu(idx, pt);
        }
        return 0;
    }

    case WM_DROPFILES: {
        HDROP hDrop = reinterpret_cast<HDROP>(wParam);
        POINT dropPt{};
        DragQueryPoint(hDrop, &dropPt);
        const bool vertDrop = IsVerticalEdge(m_edge);
        const float dropDipAlong = static_cast<float>(vertDrop ? dropPt.y : dropPt.x) / m_dpiScale;
        int insertAtPinned = -1;
        int pinnedSeen = 0;
        for (const auto& it : m_items) {
            if (it.kind == DockItemKind::PinnedApp) {
                const float itemAlong = vertDrop ? it.centerY : it.centerX;
                if (insertAtPinned < 0 && dropDipAlong < itemAlong) {
                    insertAtPinned = pinnedSeen;
                }
                ++pinnedSeen;
            }
        }
        if (insertAtPinned < 0) {
            insertAtPinned = pinnedSeen;
        }

        UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
        std::vector<std::wstring> paths;
        paths.reserve(count);
        for (UINT i = 0; i < count; ++i) {
            UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
            if (len > 0) {
                std::wstring buf(len + 1, L'\0');
                DragQueryFileW(hDrop, i, buf.data(), len + 1);
                buf.resize(len);
                paths.push_back(std::move(buf));
            }
        }
        DragFinish(hDrop);
        m_isDragHovering = false;
        if (!paths.empty() && m_callbacks.onFilesDropped) {
            m_callbacks.onFilesDropped(paths, insertAtPinned);
        }
        return 0;
    }

    case kMsgSmartHideRecheck:
        EvaluateSmartHide();
        return 0;

    case kMsgDockPreviewReady: {
        std::unique_ptr<PreviewRequest> req(reinterpret_cast<PreviewRequest*>(lParam));
        const uint64_t seq = static_cast<uint64_t>(wParam);
        if (req && m_ctx && seq == m_previewReqSeq->load(std::memory_order_acquire) &&
            !(m_ctx->Preview().IsVisible() && m_ctx->Preview().CurrentOwner() != this)) {
            m_ctx->Preview().RequestShow(std::move(*req));
            SyncHitWindowRegion(true);
        }
        return 0;
    }

    case WM_TIMER: {
        if (wParam == kTimerAutoHidePoll) {
            if (!m_autoHide) {
                KillTimer(m_overlayHwnd, kTimerAutoHidePoll);
                return 0;
            }
            UpdateAutoHide(0.09f);
            return 0;
        }
        if (wParam == kTimerSmartEdgePoll) {
            if (!m_smartObstructed || m_smartSummoned || !m_isVisible || m_externalDragLocked) {
                KillTimer(m_overlayHwnd, kTimerSmartEdgePoll);
                m_edgeTouchAt = 0;
                return 0;
            }
            POINT pt{};
            bool edgeHit = false;
            if (GetCursorPos(&pt)) {
                const bool inH = (pt.x >= m_monitorArea.left && pt.x <= m_monitorArea.right);
                const bool inV = (pt.y >= m_monitorArea.top && pt.y <= m_monitorArea.bottom);
                switch (m_edge) {
                case DockEdge::Bottom: edgeHit = inH && pt.y >= m_monitorArea.bottom - 2; break;
                case DockEdge::Top:    edgeHit = inH && pt.y <= m_monitorArea.top + 2; break;
                case DockEdge::Left:   edgeHit = inV && pt.x <= m_monitorArea.left + 2; break;
                default:               edgeHit = inV && pt.x >= m_monitorArea.right - 2; break;
                }
            }
            if (edgeHit) {
                const ULONGLONG now = GetTickCount64();
                if (m_edgeTouchAt == 0) {
                    m_edgeTouchAt = now;
                } else if (now - m_edgeTouchAt >= 90) {
                    m_edgeTouchAt = 0;
                    KillTimer(m_overlayHwnd, kTimerSmartEdgePoll);
                    m_smartSummoned = true;
                    m_smartLeaveAt = 0;
                    m_hideShift.target = 0.0f;
                    m_lastOverlayW = 0;
                    m_dirty = true;
                    SetTimer(m_overlayHwnd, kTimerSmartLeave, 50, nullptr);
                    if (m_ctx) m_ctx->RequestFrame();
                }
            } else {
                m_edgeTouchAt = 0;
            }
            return 0;
        }
        if (wParam == kTimerSmartLeave) {
            if (!m_smartSummoned || !m_smartObstructed || m_externalDragLocked) {
                KillTimer(m_overlayHwnd, kTimerSmartLeave);
                m_smartLeaveAt = 0;
                return 0;
            }
            POINT pt{};
            GetCursorPos(&pt);
            bool overDock = m_previewOpen || m_isDraggingIcon || (m_pressIndex >= 0);
            if (!overDock) {
                POINT c = pt;
                ScreenToClient(m_overlayHwnd, &c);
                const float dx = static_cast<float>(c.x) / m_dpiScale;
                const float dy = static_cast<float>(c.y) / m_dpiScale;
                bool onEdge = false;
                switch (m_edge) {
                case DockEdge::Bottom: onEdge = pt.y >= m_monitorArea.bottom - 4; break;
                case DockEdge::Top:    onEdge = pt.y <= m_monitorArea.top + 4; break;
                case DockEdge::Left:   onEdge = pt.x <= m_monitorArea.left + 4; break;
                default:               onEdge = pt.x >= m_monitorArea.right - 4; break;
                }
                overDock = IsPointInInteractiveArea(dx, dy) || onEdge;
            }
            if (overDock) {
                m_smartLeaveAt = 0;
                return 0;
            }
            const ULONGLONG now = GetTickCount64();
            if (m_smartLeaveAt == 0) {
                m_smartLeaveAt = now;
            } else if (now - m_smartLeaveAt >= 250) {
                m_smartSummoned = false;
                m_smartLeaveAt = 0;
                m_edgeTouchAt = 0;
                KillTimer(m_overlayHwnd, kTimerSmartLeave);
                m_hideShift.target = 1.0f;
                m_lastOverlayW = 0;
                m_dirty = true;
                SetTimer(m_overlayHwnd, kTimerSmartEdgePoll, 90, nullptr);
                if (m_ctx) m_ctx->RequestFrame();
            }
            return 0;
        }
        if (wParam == kTimerDockPeekShow) {
            KillTimer(m_overlayHwnd, kTimerDockPeekShow);
            if (m_pendingPeekTargetHwnd && m_previewHwnd && IsWindowVisible(m_previewHwnd) && m_previewHoverCard >= 0) {
                ShowDockAeroPeek(m_pendingPeekTargetHwnd);
            }
            return 0;
        }
        if (wParam == kTimerDockPreviewGuard) {
            if (!m_previewHwnd || !IsWindowVisible(m_previewHwnd)) {
                KillTimer(m_overlayHwnd, kTimerDockPreviewGuard);
                m_previewLeaveAt = 0;
                return 0;
            }
            // 前台窗口切换时立刻关闭预览浮窗与大屏 Peek
            HWND curFg = GetForegroundWindow();
            if (m_previewOpenedFgHwnd && curFg != m_previewOpenedFgHwnd && curFg != m_previewHwnd) {
                ClosePreview();
                return 0;
            }
            POINT pt{};
            GetCursorPos(&pt);
            RECT popRc{};
            GetWindowRect(m_previewHwnd, &popRc);

            bool inSafeZone = PtInRect(&popRc, pt) != FALSE;
            if (!inSafeZone && m_previewIndex >= 0 && static_cast<size_t>(m_previewIndex) < m_items.size()) {
                const auto& it = m_items[static_cast<size_t>(m_previewIndex)];
                const float half = it.drawSize * 0.5f + 6.0f;
                POINT tl{ static_cast<LONG>(std::lround((it.centerX - half) * m_dpiScale)),
                          static_cast<LONG>(std::lround((it.centerY - half) * m_dpiScale)) };
                POINT br{ static_cast<LONG>(std::lround((it.centerX + half) * m_dpiScale)),
                          static_cast<LONG>(std::lround((it.centerY + half) * m_dpiScale)) };
                ClientToScreen(m_overlayHwnd, &tl);
                ClientToScreen(m_overlayHwnd, &br);
                RECT trigRc{ tl.x, tl.y, br.x, br.y };
                // 透明桥接区域：无缝连接触发图标与预览浮窗
                RECT bridgeRc{
                    std::min(trigRc.left, popRc.left),
                    std::min(popRc.bottom, trigRc.top),
                    std::max(trigRc.right, popRc.right),
                    std::max(popRc.bottom, trigRc.top)
                };
                if (PtInRect(&trigRc, pt) || PtInRect(&bridgeRc, pt)) {
                    inSafeZone = true;
                }
            }

            // 浮窗安全区外发生点击 → 立刻关闭预览与全屏 Peek
            if (!inSafeZone &&
                (((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                 ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0))) {
                ClosePreview();
                return 0;
            }
            if (inSafeZone) {
                m_previewLeaveAt = 0;
                return 0;
            }
            const ULONGLONG nowTick = GetTickCount64();
            if (m_previewLeaveAt == 0) {
                m_previewLeaveAt = nowTick;
            } else if (nowTick - m_previewLeaveAt >= 200) {
                ClosePreview();
            }
            return 0;
        }
        return 0;
    }

    case WM_DPICHANGED: {
        UINT newDpi = HIWORD(wParam);
        m_dpiScale = static_cast<float>(newDpi) / 96.0f;
        RefreshDisplayGeometry();
        return 0;
    }

    default:
        return DefWindowProcW(m_overlayHwnd, msg, wParam, lParam);
    }
}

} // namespace lg
