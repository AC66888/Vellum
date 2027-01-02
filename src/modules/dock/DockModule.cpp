#include "modules/dock/DockModule.h"
#include "core/AppContext.h"
#include "core/IconCache.h"
#include "core/WorkerPool.h"

#include <commdlg.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <propsys.h>
#include <propkey.h>
#include <shlwapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace lg {

namespace {

struct WindowMatchQuery {
    std::wstring targetExeLower;
    HWND matchedHwnd = nullptr;
};

struct RunningGroupRecord {
    std::wstring groupKey;
    std::wstring fullPath;
    std::wstring exeLower;
    std::wstring displayName;
    std::wstring relaunchIcon;
    HWND sampleHwnd = nullptr;
    bool isDedicatedPwa = false;
};

struct RunningEnumState {
    std::unordered_set<std::wstring> runningKeys;
    std::unordered_map<std::wstring, RunningGroupRecord> groups;
    std::unordered_map<std::wstring, int> windowCounts;
    std::vector<std::wstring> orderedKeys;
};

std::wstring ToLowerStr(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(std::towlower(c));
    });
    return s;
}

bool IsBrowserHostExe(const std::wstring& exeLower) {
    return exeLower == L"chrome.exe" ||
           exeLower == L"msedge.exe" ||
           exeLower == L"chrome_proxy.exe" ||
           exeLower == L"brave.exe" ||
           exeLower == L"vivaldi.exe" ||
           exeLower == L"opera.exe";
}

bool IsDedicatedPwaAumid(const std::wstring& aumidLower, const std::wstring& exeLower) {
    if (aumidLower.empty()) {
        return false;
    }
    if (aumidLower.find(L"_crx_") != std::wstring::npos ||
        aumidLower.find(L"_app_") != std::wstring::npos ||
        aumidLower.find(L"webapp") != std::wstring::npos ||
        aumidLower.find(L"pwa") != std::wstring::npos) {
        return true;
    }
    // 对齐 StatusBar 规则：Chrome / Brave 独立 PWA 应用（如 Muse）AUMID 为 chrome.<hash>
    if (exeLower == L"chrome.exe" || exeLower == L"chrome_proxy.exe") {
        return aumidLower != L"chrome" && aumidLower.rfind(L"chrome.", 0) == 0;
    }
    if (exeLower == L"brave.exe") {
        return aumidLower != L"brave" && aumidLower.rfind(L"brave.", 0) == 0;
    }
    return false;
}

std::wstring ReadPropString(IPropertyStore* ps, REFPROPERTYKEY key) {
    if (!ps) {
        return {};
    }
    PROPVARIANT pv;
    PropVariantInit(&pv);
    std::wstring out;
    if (SUCCEEDED(ps->GetValue(key, &pv))) {
        if (pv.vt == VT_LPWSTR && pv.pwszVal) {
            out = pv.pwszVal;
        }
        PropVariantClear(&pv);
    }
    return out;
}

std::wstring ExtractAppIdFromArgsLower(const std::wstring& args) {
    const std::wstring low = ToLowerStr(args);
    size_t pos = low.find(L"--app-id=");
    if (pos != std::wstring::npos) {
        pos += 9;
        size_t end = low.find_first_of(L" \t\"", pos);
        return low.substr(pos, end == std::wstring::npos ? std::wstring::npos : end - pos);
    }
    pos = low.find(L"--app=");
    if (pos != std::wstring::npos) {
        pos += 6;
        size_t end = low.find_first_of(L" \t\"", pos);
        return low.substr(pos, end == std::wstring::npos ? std::wstring::npos : end - pos);
    }
    return {};
}

bool GetWindowProcessInfo(HWND hwnd, std::wstring& outFullPath, std::wstring& outExeLower) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) {
        return false;
    }

    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) {
        return false;
    }

    wchar_t path[MAX_PATH]{};
    DWORD size = MAX_PATH;
    bool ok = false;
    if (QueryFullProcessImageNameW(hProc, 0, path, &size)) {
        outFullPath = path;
        std::wstring filename = std::filesystem::path(path).filename().wstring();
        outExeLower = ToLowerStr(std::move(filename));
        ok = !outExeLower.empty();
    }
    CloseHandle(hProc);
    return ok;
}

bool GetWindowIdentity(
    HWND hwnd,
    std::wstring& outGroupKey,
    std::wstring& outFullPath,
    std::wstring& outExeLower,
    std::wstring& outDisplayName,
    std::wstring& outRelaunchIcon,
    bool& outIsDedicatedPwa)
{
    if (!GetWindowProcessInfo(hwnd, outFullPath, outExeLower)) {
        return false;
    }
    outIsDedicatedPwa = false;
    outRelaunchIcon.clear();
    outDisplayName.clear();

    std::wstring aumid;
    std::wstring relaunchCmd;
    Microsoft::WRL::ComPtr<IPropertyStore> ps;
    if (SUCCEEDED(SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(&ps))) && ps) {
        aumid = ReadPropString(ps.Get(), PKEY_AppUserModel_ID);
        outRelaunchIcon = ReadPropString(ps.Get(), PKEY_AppUserModel_RelaunchIconResource);
        relaunchCmd = ReadPropString(ps.Get(), PKEY_AppUserModel_RelaunchCommand);
    }
    const std::wstring aumidLower = ToLowerStr(aumid);
    const std::wstring relaunchLower = ToLowerStr(relaunchCmd);

    if (IsBrowserHostExe(outExeLower)) {
        const bool hasPwaArgs = relaunchLower.find(L"--app-id=") != std::wstring::npos ||
                                relaunchLower.find(L"--app=") != std::wstring::npos ||
                                outExeLower == L"chrome_proxy.exe";
        // 严格仅对明确 PWA AUMID 或 --app-id/--app / chrome_proxy.exe 独立拆组；普通 Edge/Chrome 窗口统一归并到基础浏览器键
        if (IsDedicatedPwaAumid(aumidLower, outExeLower) || hasPwaArgs) {
            outIsDedicatedPwa = true;
            if (!aumidLower.empty()) {
                outGroupKey = L"aumid:" + aumidLower;
            } else {
                const std::wstring appId = ExtractAppIdFromArgsLower(relaunchCmd);
                outGroupKey = !appId.empty() ? (L"pwa:" + outExeLower + L":" + appId)
                                             : (L"pwa:" + outExeLower + L":" + std::to_wstring(reinterpret_cast<uintptr_t>(hwnd)));
            }
            wchar_t titleBuf[256]{};
            if (GetWindowTextW(hwnd, titleBuf, ARRAYSIZE(titleBuf)) > 0) {
                outDisplayName = titleBuf;
                const size_t sep = outDisplayName.find(L" - ");
                if (sep != std::wstring::npos && sep > 0 && sep < 36) {
                    outDisplayName = outDisplayName.substr(0, sep);
                }
            }
            if (outDisplayName.empty()) {
                outDisplayName = std::filesystem::path(outFullPath).stem().wstring();
            }
            return true;
        }
        outGroupKey = outExeLower;
        outDisplayName = std::filesystem::path(outFullPath).stem().wstring();
        return true;
    }

    if (outExeLower == L"applicationframehost.exe") {
        if (!aumidLower.empty()) {
            outIsDedicatedPwa = true;
            outGroupKey = L"aumid:" + aumidLower;
            wchar_t titleBuf[256]{};
            if (GetWindowTextW(hwnd, titleBuf, ARRAYSIZE(titleBuf)) > 0) {
                outDisplayName = titleBuf;
            }
            return true;
        }
    }

    outGroupKey = outExeLower;
    outDisplayName = std::filesystem::path(outFullPath).stem().wstring();
    return true;
}

std::wstring ComputePinnedGroupKey(const DockAppItem& app) {
    if (app.path.rfind(L"shell:AppsFolder\\", 0) == 0) {
        return L"aumid:" + ToLowerStr(app.path.substr(17));
    }
    std::wstring exeLower = ToLowerStr(std::filesystem::path(app.path).filename().wstring());
    if (IsBrowserHostExe(exeLower) && !app.args.empty()) {
        const std::wstring appId = ExtractAppIdFromArgsLower(app.args);
        if (!appId.empty()) {
            return L"pwa:" + exeLower + L":" + appId;
        }
    }
    return exeLower;
}

bool PinnedMatchesRunningKey(const std::wstring& pinnedKey, const std::wstring& runningKey) {
    if (pinnedKey.empty() || runningKey.empty()) {
        return false;
    }
    if (pinnedKey == runningKey) {
        return true;
    }
    // 兼容 pwa:chrome.exe:<appId> 与 aumid:chrome._crx_<appId> 的互相匹配
    if (pinnedKey.rfind(L"pwa:", 0) == 0 && runningKey.rfind(L"aumid:", 0) == 0) {
        const size_t lastColon = pinnedKey.rfind(L':');
        if (lastColon != std::wstring::npos && lastColon + 1 < pinnedKey.size()) {
            const std::wstring id = pinnedKey.substr(lastColon + 1);
            if (id.size() >= 6 && runningKey.find(id) != std::wstring::npos) {
                return true;
            }
        }
    }
    return false;
}

bool IsIgnoredSystemHostExe(const std::wstring& exeLower) {
    return exeLower == L"explorer.exe" ||
           exeLower == L"liquidglass.exe" ||
           exeLower == L"vellum.exe" ||
           exeLower == L"applicationframehost.exe" ||
           exeLower == L"textinputhost.exe" ||
           exeLower == L"searchhost.exe" ||
           exeLower == L"shellexperiencehost.exe" ||
           exeLower == L"startmenuexperiencehost.exe" ||
           exeLower == L"lockapp.exe";
}

bool IsRealAppWindow(HWND hwnd) {
    if (!IsWindowVisible(hwnd)) {
        return false;
    }
    if (GetWindow(hwnd, GW_OWNER) != nullptr) {
        return false;
    }
    LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((exStyle & WS_EX_TOOLWINDOW) != 0) {
        return false;
    }
    BOOL cloaked = FALSE;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) {
        return false;
    }
    RECT rc{};
    GetWindowRect(hwnd, &rc);
    if ((rc.right - rc.left) == 0 && (rc.bottom - rc.top) == 0 && !IsIconic(hwnd)) {
        return false;
    }
    return true;
}

BOOL CALLBACK EnumRunningAppsProc(HWND hwnd, LPARAM lParam) {
    if (!IsRealAppWindow(hwnd)) {
        return TRUE;
    }
    auto* st = reinterpret_cast<RunningEnumState*>(lParam);
    RunningGroupRecord rec;
    if (GetWindowIdentity(hwnd, rec.groupKey, rec.fullPath, rec.exeLower, rec.displayName, rec.relaunchIcon, rec.isDedicatedPwa)) {
        rec.sampleHwnd = hwnd;
        st->runningKeys.insert(rec.groupKey);
        ++st->windowCounts[rec.groupKey];
        if (!st->groups.contains(rec.groupKey)) {
            st->orderedKeys.push_back(rec.groupKey);
            st->groups.emplace(rec.groupKey, std::move(rec));
        }
    }
    return TRUE;
}

BOOL CALLBACK EnumFindWindowProc(HWND hwnd, LPARAM lParam) {
    if (!IsRealAppWindow(hwnd)) {
        return TRUE;
    }
    auto* query = reinterpret_cast<WindowMatchQuery*>(lParam);
    std::wstring fullPath, exeLower;
    if (GetWindowProcessInfo(hwnd, fullPath, exeLower) && exeLower == query->targetExeLower) {
        query->matchedHwnd = hwnd;
        return FALSE;
    }
    return TRUE;
}

} // namespace

DockModule::~DockModule() {
    Shutdown();
}

bool DockModule::Init(AppContext& ctx) {
    m_ctx = &ctx;
    ctx.SetDockSummonHandler([this]() {
        if (!m_ctx) {
            return;
        }
        // 自动隐藏模式且 Dock 已创建时，按热键切换呼出/收起而不销毁 Dock
        if (m_window.IsCreated() && m_ctx->ConfigMgr().Config().dockAutoHide != 0) {
            m_window.ToggleSummon();
            return;
        }
        SetEnabled(!IsEnabled());
    });
    ctx.SetDockExternalDragHandlers(
        [this](POINT screenPt) -> bool {
            return m_window.IsCreated() && m_window.HandleExternalDragMove(screenPt);
        },
        [this]() {
            if (m_window.IsCreated()) {
                m_window.HandleExternalDragLeave();
            }
        },
        [this](const std::wstring& path, const std::wstring& name, const std::wstring& aumid, bool isUwp, POINT screenPt) -> bool {
            if (!m_window.IsCreated() || !m_ctx) {
                return false;
            }
            const bool inZone = m_window.HandleExternalDragMove(screenPt);
            const int insertPos = m_window.ResolvePinnedInsertIndex();
            m_window.HandleExternalDragLeave();
            if (!inZone) {
                return false;
            }
            std::wstring target = (isUwp && !aumid.empty()) ? (L"shell:AppsFolder\\" + aumid) : path;
            if (target.empty()) {
                return false;
            }
            PinDroppedFiles({ target }, insertPos);
            // 若是 UWP 且名称可优化，补齐显示名
            if (isUwp && !name.empty()) {
                auto& pinned = m_ctx->ConfigMgr().Config().pinnedApps;
                for (auto& p : pinned) {
                    if (_wcsicmp(p.path.c_str(), target.c_str()) == 0) {
                        p.name = name;
                        break;
                    }
                }
                m_ctx->ConfigMgr().Save();
                RebuildItems();
            }
            return true;
        });
    if (ctx.ConfigMgr().Config().dockEnabled) {
        SetEnabled(true);
    }
    // 禁用 DockGenie 伪最小化动画：其 kMaxCaptureW=720px 与 m_fromRect(0,0) 坐标系不一致，
    // 会在桌面左上角绘制约 1/3 大小的残影幻影；改用干净的 Windows 原生底边最小化动画（0 残影、0 后台 PrintWindow 占用）。
    return true;
}

bool DockModule::IsEnabled() const {
    return m_window.IsCreated();
}

void DockModule::SetEnabled(bool enabled) {
    if (!m_ctx) {
        return;
    }
    m_ctx->ConfigMgr().Config().dockEnabled = enabled;
    if (enabled && !m_window.IsCreated()) {
        DockWindow::Callbacks cb;
        cb.onIconActivated = [this](size_t idx, bool forceNew) { ActivateApp(idx, forceNew); };
        cb.onIconUnpinned = [this](size_t idx) { UnpinItem(idx); };
        cb.onIconPinned = [this](size_t idx) { PinRunningApp(idx); };
        cb.onMoveIcon = [this](size_t idx, bool moveLeft) { MovePinnedItem(idx, moveLeft); };
        cb.onIconReordered = [this](size_t fromIdx, size_t toIdx) { ReorderItem(fromIdx, toIdx); };
        cb.onReorderCommitted = [this]() { CommitItemOrder(); };
        cb.onAddAppDialog = [this]() { AddAppViaDialog(); };
        cb.onAddFolderDialog = [this]() { AddFolderViaDialog(); };
        cb.onEmptyRecycleBin = [this]() { EmptyRecycleBin(); };
        cb.onRestoreBuiltins = [this]() { RestoreBuiltinIcons(); };
        cb.onHoverEntered = [this]() { RefreshRecycleBinState(); };
        cb.onFilesDropped = [this](const std::vector<std::wstring>& paths, int insertAt) { PinDroppedFiles(paths, insertAt); };
        if (m_window.Create(*m_ctx, std::move(cb))) {
            // 启动即应用外观/停靠配置，否则布局一直停留在默认底边
            m_window.ApplyAppearanceConfig();
            RefreshRecycleBinState();
            RebuildItems();
            RefreshRunningIndicators();
            if (m_ctx->IsFullscreen()) {
                m_window.SetVisibleForFullscreen(false);
            }
            m_ctx->RequestFrame();
        }
    } else if (!enabled && m_window.IsCreated()) {
        m_window.Destroy();
        m_runningUnpinned.clear();
        m_ctx->TrimProcessMemory();
    }
    m_ctx->ConfigMgr().Save();
}

void DockModule::ApplyAppearanceConfig(bool saveConfig) {
    m_window.ApplyAppearanceConfig();
    if (m_ctx) {
        m_ctx->ConfigMgr().Config().dockInitialized = true;
        if (saveConfig) {
            m_ctx->ConfigMgr().Save();
        }
    }
}

void DockModule::Shutdown() {
    if (m_runScan) {
        m_runScan->alive.store(false, std::memory_order_release);
    }
    if (m_rbShared) {
        m_rbShared->alive.store(false, std::memory_order_release);
    }
    m_window.Destroy();
    m_runningUnpinned.clear();
    m_pwaIconCache.clear();
    m_ctx = nullptr;
}

void DockModule::OnFullscreenChanged(bool isFullscreen) {
    m_window.SetVisibleForFullscreen(!isFullscreen);
}

void DockModule::OnDesktopShown() {
    m_window.EnsureTopmostOverDesktop();
}

void DockModule::OnRunningAppsChanged() {
    RefreshRunningIndicators();
    RefreshRecycleBinState();
}

void DockModule::OnThemeChanged(bool isLightTheme) {
    m_window.RefreshTheme(isLightTheme);
}

void DockModule::OnThemePresetChanged(const std::string&) {
    if (m_ctx) {
        m_window.RefreshTheme(m_ctx->CurrentThemePalette().isLight);
    }
}

void DockModule::OnDisplayChanged() {
    if (m_window.IsCreated()) {
        RebuildItems();
    }
    m_window.RefreshDisplayGeometry();
}

void DockModule::OnDeviceLost() {
    m_pwaIconCache.clear();
    m_window.OnDeviceLost();
}

void DockModule::OnDeviceRestored() {
    m_window.OnDeviceRestored();
    RebuildItems();
    RefreshRunningIndicators();
}

bool DockModule::OnRenderFrame(float dt) {
    ApplyPendingRunningIndicators();
    const int rbState = m_rbShared ? m_rbShared->pendingState.exchange(-1, std::memory_order_acq_rel) : -1;
    if (rbState >= 0) {
        const bool hasItems = (rbState != 0);
        if (hasItems != m_recycleBinHasItems) {
            m_recycleBinHasItems = hasItems;
            auto& items = m_window.Items();
            for (auto& item : items) {
                if (item.kind == DockItemKind::RecycleBin) {
                    item.builtin = m_recycleBinHasItems ? DockBuiltinIcon::RecycleBinFull : DockBuiltinIcon::RecycleBinEmpty;
                    item.name = m_recycleBinHasItems ? L"回收站（有项目）" : L"回收站（空）";
                    break;
                }
            }
        }
    }
    return m_window.StepAndRender(dt);
}

void DockModule::RefreshRecycleBinState() {
    if (!m_rbShared || !m_ctx) {
        return;
    }
    if (m_rbShared->inFlight.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    auto shared = m_rbShared;
    HWND hostHwnd = m_ctx->HostHwnd();
    const bool posted = WorkerPool::Instance().Post([shared, hostHwnd]() {
        SHQUERYRBINFO rbInfo{};
        rbInfo.cbSize = sizeof(rbInfo);
        const bool hasItems = SUCCEEDED(SHQueryRecycleBinW(nullptr, &rbInfo)) && (rbInfo.i64NumItems > 0);
        if (shared->alive.load(std::memory_order_acquire)) {
            shared->pendingState.store(hasItems ? 1 : 0, std::memory_order_release);
            if (hostHwnd && IsWindow(hostHwnd)) {
                PostMessageW(hostHwnd, AppContext::kRenderFrameMsg, 0, 0);
            }
        }
        shared->inFlight.store(false, std::memory_order_release);
    });
    if (!posted) {
        m_rbShared->inFlight.store(false, std::memory_order_release);
    }
}

void DockModule::RebuildItems() {
    if (!m_ctx || !m_window.IsCreated()) {
        return;
    }

    ID2D1DeviceContext* d2d = m_window.DeviceContext();
    IWICImagingFactory* wic = m_ctx->Graphics().WICFactory();
    // 自动清理历史配置中可能残留的同 AppKey 重复固定项（例如重复的 Edge / Antigravity）
    {
        auto& pinnedMut = m_ctx->ConfigMgr().Config().pinnedApps;
        std::vector<std::wstring> seenKeys;
        bool deduped = false;
        for (auto it = pinnedMut.begin(); it != pinnedMut.end(); ) {
            const std::wstring k = ComputePinnedGroupKey(*it);
            bool isDup = false;
            for (const auto& sk : seenKeys) {
                if (PinnedMatchesRunningKey(sk, k) || PinnedMatchesRunningKey(k, sk)) {
                    isDup = true;
                    break;
                }
            }
            if (isDup) {
                it = pinnedMut.erase(it);
                deduped = true;
            } else {
                seenKeys.push_back(k);
                ++it;
            }
        }
        if (deduped) {
            m_ctx->ConfigMgr().Config().dockInitialized = true;
            m_ctx->ConfigMgr().Save();
        }
    }

    const auto& cfg = m_ctx->ConfigMgr().Config();

    std::vector<DockIconViewModel> viewModels;
    viewModels.reserve(1 + cfg.pinnedApps.size() + m_runningUnpinned.size() + cfg.pinnedFolders.size() + 3);

    const UINT iconPx = std::clamp(
        static_cast<UINT>(std::lround(72.0f * m_window.DpiScale())),
        64u,
        96u);

    // ===== 左侧区（section = 0）：彩色九宫格启动台 + 已固定应用 + 正在运行的未固定应用 =====
    if (cfg.dockShowLaunchpad) {
        DockIconViewModel lp;
        lp.name = L"启动台";
        lp.builtin = DockBuiltinIcon::Launchpad;
        lp.kind = DockItemKind::Launchpad;
        lp.section = 0;
        viewModels.push_back(std::move(lp));
    }

    for (size_t i = 0; i < cfg.pinnedApps.size(); ++i) {
        const auto& app = cfg.pinnedApps[i];
        DockIconViewModel vm;
        vm.name = app.name;
        vm.targetPath = app.path;
        vm.groupKey = ComputePinnedGroupKey(app);
        vm.kind = DockItemKind::PinnedApp;
        vm.section = 0;
        vm.configIndex = static_cast<int>(i);
        auto bmp = m_ctx->Icons().GetIconBitmap(d2d, wic, app.path, app.iconPath, app.iconIndex, iconPx);
        vm.bitmap = bmp.Get();
        viewModels.push_back(std::move(vm));
    }

    for (size_t i = 0; i < m_runningUnpinned.size(); ++i) {
        const auto& app = m_runningUnpinned[i];
        DockIconViewModel vm;
        vm.name = app.name;
        vm.targetPath = app.fullPath;
        vm.groupKey = app.groupKey;
        vm.kind = DockItemKind::RunningApp;
        vm.section = 0;
        vm.configIndex = static_cast<int>(i);
        vm.isRunning = true;

        ID2D1Bitmap1* resolvedBmp = nullptr;
        if (app.isDedicatedPwa) {
            // 严格 PWA 图标优先级：1) PKEY_AppUserModel_RelaunchIconResource -> 2) WM_GETICON(ICON_BIG/SMALL2) -> 严禁将 Chrome GCLP_HICON 永久写入 PWA 缓存
            auto it = m_pwaIconCache.find(app.groupKey);
            if (it != m_pwaIconCache.end() && it->second) {
                resolvedBmp = it->second.Get();
            }
            if (!resolvedBmp && !app.relaunchIcon.empty()) {
                wchar_t iconBuf[MAX_PATH]{};
                wcsncpy_s(iconBuf, app.relaunchIcon.c_str(), _TRUNCATE);
                const int iconIdx = PathParseIconLocationW(iconBuf);
                wchar_t expanded[MAX_PATH]{};
                const wchar_t* finalPath = (ExpandEnvironmentStringsW(iconBuf, expanded, MAX_PATH) > 0) ? expanded : iconBuf;
                auto bmp = m_ctx->Icons().GetIconBitmap(d2d, wic, finalPath, finalPath, iconIdx, iconPx);
                if (bmp) {
                    resolvedBmp = bmp.Get();
                    m_pwaIconCache[app.groupKey] = std::move(bmp);
                }
            }
            if (!resolvedBmp && app.sampleHwnd && IsWindow(app.sampleHwnd)) {
                HICON hIcon = nullptr;
                DWORD_PTR res = 0;
                if (SendMessageTimeoutW(app.sampleHwnd, WM_GETICON, ICON_BIG, 0, SMTO_ABORTIFHUNG, 30, &res) != 0 && res != 0) {
                    hIcon = reinterpret_cast<HICON>(res);
                }
                if (!hIcon && SendMessageTimeoutW(app.sampleHwnd, WM_GETICON, ICON_SMALL2, 0, SMTO_ABORTIFHUNG, 30, &res) != 0 && res != 0) {
                    hIcon = reinterpret_cast<HICON>(res);
                }
                if (hIcon) {
                    auto bmp = IconCache::CreateBitmapFromHIcon(d2d, wic, hIcon, iconPx);
                    if (bmp) {
                        resolvedBmp = bmp.Get();
                        m_pwaIconCache[app.groupKey] = std::move(bmp);
                    }
                }
            }
        }
        if (!resolvedBmp) {
            auto bmp = m_ctx->Icons().GetIconBitmap(d2d, wic, app.fullPath, L"", 0, iconPx);
            resolvedBmp = bmp.Get();
        }
        vm.bitmap = resolvedBmp;
        viewModels.push_back(std::move(vm));
    }

    // ===== 工具区（section = 1）：已固定文件夹 + 设置中心齿轮 + 控制中心 =====
    for (size_t i = 0; i < cfg.pinnedFolders.size(); ++i) {
        const auto& folder = cfg.pinnedFolders[i];
        DockIconViewModel vm;
        vm.name = folder.name;
        vm.targetPath = folder.path;
        vm.kind = DockItemKind::PinnedFolder;
        vm.section = 1;
        vm.configIndex = static_cast<int>(i);
        vm.builtin = DockBuiltinIcon::Folder;
        auto bmp = m_ctx->Icons().GetIconBitmap(d2d, wic, folder.path, folder.iconPath, folder.iconIndex, iconPx);
        vm.bitmap = bmp.Get();
        viewModels.push_back(std::move(vm));
    }

    if (cfg.dockShowSettings) {
        DockIconViewModel settingsVm;
        settingsVm.name = L"设置中心";
        settingsVm.builtin = DockBuiltinIcon::Settings;
        settingsVm.kind = DockItemKind::Settings;
        settingsVm.section = 1;
        viewModels.push_back(std::move(settingsVm));
    }
    if (cfg.dockShowControlCenter) {
        DockIconViewModel ccVm;
        ccVm.name = L"控制中心";
        ccVm.builtin = DockBuiltinIcon::ControlCenter;
        ccVm.kind = DockItemKind::ControlCenter;
        ccVm.section = 1;
        viewModels.push_back(std::move(ccVm));
    }

    // ===== 最右侧区（section = 2）：原生回收站 =====
    if (cfg.dockShowRecycleBin) {
        DockIconViewModel trashVm;
        trashVm.name = m_recycleBinHasItems ? L"回收站（有项目）" : L"回收站（空）";
        trashVm.builtin = m_recycleBinHasItems ? DockBuiltinIcon::RecycleBinFull : DockBuiltinIcon::RecycleBinEmpty;
        trashVm.kind = DockItemKind::RecycleBin;
        trashVm.section = 2;
        viewModels.push_back(std::move(trashVm));
    }

    m_window.SetItems(std::move(viewModels));
}

void DockModule::RefreshRunningIndicators() {
    if (!m_ctx || !m_window.IsCreated() || !m_runScan) {
        return;
    }
    if (m_runScan->inFlight.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    auto shared = m_runScan;
    HWND hostHwnd = m_ctx->HostHwnd();
    const bool posted = WorkerPool::Instance().Post([shared, hostHwnd]() {
        RunningEnumState st;
        EnumWindows(&EnumRunningAppsProc, reinterpret_cast<LPARAM>(&st));
        const bool explorerRunning = (FindWindowW(L"CabinetWClass", nullptr) != nullptr);
        if (shared->alive.load(std::memory_order_acquire)) {
            {
                std::lock_guard<std::mutex> lock(shared->mtx);
                shared->windowCounts = std::move(st.windowCounts);
                shared->explorerRunning = explorerRunning;
            }
            shared->ready.store(true, std::memory_order_release);
            if (hostHwnd && IsWindow(hostHwnd)) {
                PostMessageW(hostHwnd, AppContext::kRenderFrameMsg, 0, 0);
            }
        }
        shared->inFlight.store(false, std::memory_order_release);
    });
    if (!posted) {
        m_runScan->inFlight.store(false, std::memory_order_release);
    }
}

void DockModule::ApplyPendingRunningIndicators() {
    if (!m_ctx || !m_window.IsCreated() || !m_runScan) {
        return;
    }
    if (!m_runScan->ready.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    std::unordered_map<std::wstring, int> windowCounts;
    bool explorerRunning = false;
    {
        std::lock_guard<std::mutex> lock(m_runScan->mtx);
        windowCounts = m_runScan->windowCounts;
        explorerRunning = m_runScan->explorerRunning;
    }

    if (!m_runningUnpinned.empty()) {
        m_runningUnpinned.clear();
        RebuildItems();
    }

    auto& items = m_window.Items();
    bool changed = false;
    for (auto& item : items) {
        if (item.kind != DockItemKind::PinnedApp && item.kind != DockItemKind::RunningApp) {
            continue;
        }
        const std::wstring key = !item.groupKey.empty() ? item.groupKey : ExtractExeNameLower(item.targetPath);
        bool isRunning = false;
        int wc = 0;
        if (key == L"explorer.exe") {
            isRunning = explorerRunning;
            if (isRunning) {
                wc = 1;
            }
        } else {
            for (const auto& [rk, cnt] : windowCounts) {
                if (PinnedMatchesRunningKey(key, rk)) {
                    isRunning = true;
                    wc += cnt;
                }
            }
        }
        if (item.isRunning != isRunning) {
            item.isRunning = isRunning;
            changed = true;
        }
        if (item.windowCount != wc) {
            item.windowCount = wc;
            changed = true;
        }
    }

    if (changed) {
        m_ctx->RequestFrame();
    }
}

void DockModule::ActivateApp(size_t index, bool forceNewInstance) {
    if (!m_ctx) {
        return;
    }
    const auto& items = m_window.Items();
    if (index >= items.size()) {
        return;
    }

    const auto& item = items[index];
    switch (item.kind) {
    case DockItemKind::Launchpad:
        m_ctx->ToggleLauncher();
        return;
    case DockItemKind::Settings:
        m_ctx->ToggleSettings();
        return;
    case DockItemKind::ControlCenter:
        m_ctx->ToggleControlCenter();
        return;
    case DockItemKind::RecycleBin:
        WorkerPool::Instance().Post([]() {
            ShellExecuteW(nullptr, L"open", L"shell:RecycleBinFolder", nullptr, nullptr, SW_SHOWNORMAL);
        });
        return;
    case DockItemKind::PinnedFolder: {
        std::wstring folderPath = item.targetPath;
        WorkerPool::Instance().Post([p = std::move(folderPath)]() {
            ShellExecuteW(nullptr, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        });
        return;
    }
    default:
        break;
    }

    std::wstring launchPath = item.targetPath;
    std::wstring launchArgs;
    if (item.kind == DockItemKind::PinnedApp && item.configIndex >= 0) {
        const auto& pinned = m_ctx->ConfigMgr().Config().pinnedApps;
        if (static_cast<size_t>(item.configIndex) < pinned.size()) {
            launchPath = pinned[static_cast<size_t>(item.configIndex)].path;
            launchArgs = pinned[static_cast<size_t>(item.configIndex)].args;
        }
    }

    std::wstring exeLower = ExtractExeNameLower(launchPath);
    if (!forceNewInstance) {
        // 收集该应用全部可见顶层窗口（按 Z 序从最近活跃到最旧）
        std::vector<HWND> appWins;
        if (exeLower == L"explorer.exe") {
            EnumWindows([](HWND h, LPARAM lp) -> BOOL {
                if (!IsRealAppWindow(h)) return TRUE;
                wchar_t cls[64]{};
                if (GetClassNameW(h, cls, ARRAYSIZE(cls)) > 0 && wcscmp(cls, L"CabinetWClass") == 0) {
                    reinterpret_cast<std::vector<HWND>*>(lp)->push_back(h);
                }
                return TRUE;
            }, reinterpret_cast<LPARAM>(&appWins));
        } else if (launchPath.rfind(L"shell:AppsFolder\\", 0) != 0) {
            const std::wstring targetGroup = !item.groupKey.empty() ? item.groupKey : exeLower;
            const std::wstring targetNameLow = ToLowerStr(item.name);
            struct WinGroupCtx { std::wstring key; std::wstring nameLow; std::vector<HWND>* out; } wctx{ targetGroup, targetNameLow, &appWins };
            EnumWindows([](HWND h, LPARAM lp) -> BOOL {
                if (!IsRealAppWindow(h)) return TRUE;
                auto* c = reinterpret_cast<WinGroupCtx*>(lp);
                std::wstring gk, fp, ex, dn, ri;
                bool pwa = false;
                if (GetWindowIdentity(h, gk, fp, ex, dn, ri, pwa)) {
                    bool matched = PinnedMatchesRunningKey(c->key, gk);
                    // 兼容 Chrome PWA .lnk (--app-id=<32位ID>) 与窗口 AUMID (chrome.<16位hash>) 的激活匹配
                    if (!matched && pwa && c->key.rfind(L"pwa:", 0) == 0 && !c->nameLow.empty()) {
                        const std::wstring dnLow = ToLowerStr(dn);
                        if (!dnLow.empty() && (dnLow.find(c->nameLow) != std::wstring::npos || c->nameLow.find(dnLow) != std::wstring::npos)) {
                            matched = true;
                        }
                    }
                    if (matched) {
                        c->out->push_back(h);
                    }
                }
                return TRUE;
            }, reinterpret_cast<LPARAM>(&wctx));
        }

        if (!appWins.empty()) {
            const HWND lastFg = m_ctx->LastExternalForegroundHwnd();
            if (appWins.size() == 1) {
                HWND hw = appWins.front();
                if (IsIconic(hw)) {
                    WindowPreviewPopup::ForceActivateWindowAsync(hw, launchPath);
                } else if (hw == lastFg) {
                    WindowPreviewPopup::MinimizeWindowReliably(hw);
                } else {
                    WindowPreviewPopup::ForceActivateWindowAsync(hw, launchPath);
                }
                return;
            }
            // 多窗口运行：若最后活跃的外部前台窗属于该应用组则发送 SC_MINIMIZE 优雅最小化，否则还原并激活该组最近活跃窗口
            for (HWND hw : appWins) {
                if (hw == lastFg && !IsIconic(hw)) {
                    WindowPreviewPopup::MinimizeWindowReliably(hw);
                    return;
                }
            }
            WindowPreviewPopup::ForceActivateWindowAsync(appWins.front(), launchPath);
            return;
        }
    }

    // 异步共享线程池启动 UWP / Win32 应用，统一读取 NCM CDP 开关
    const bool allowNcmCdp = WindowPreviewPopup::IsNcmCdpSyncEnabled();
    WorkerPool::Instance().Post([path = std::move(launchPath), args = std::move(launchArgs), allowNcmCdp]() {
        HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        if (path.rfind(L"shell:AppsFolder\\", 0) == 0) {
            std::wstring aumid = path.substr(17);
            Microsoft::WRL::ComPtr<IApplicationActivationManager> aam;
            if (SUCCEEDED(CoCreateInstance(CLSID_ApplicationActivationManager, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&aam))) && aam) {
                DWORD pid = 0;
                if (SUCCEEDED(aam->ActivateApplication(aumid.c_str(), nullptr, AO_NONE, &pid))) {
                    if (SUCCEEDED(hrCo)) CoUninitialize();
                    return;
                }
            }
        }
        std::wstring effectiveArgs = args;
        if (allowNcmCdp) {
            std::wstring lowPath = path;
            for (wchar_t& ch : lowPath) if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
            if (lowPath.find(L"cloudmusic.exe") != std::wstring::npos &&
                effectiveArgs.find(L"remote-debugging-port") == std::wstring::npos) {
                if (!effectiveArgs.empty()) effectiveArgs += L" ";
                effectiveArgs += L"--remote-debugging-port=9222";
            }
        }
        std::wstring workDir;
        const size_t sep = path.find_last_of(L"\\/");
        if (sep != std::wstring::npos) workDir = path.substr(0, sep);
        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.lpVerb = L"open";
        sei.lpFile = path.c_str();
        sei.lpParameters = effectiveArgs.empty() ? nullptr : effectiveArgs.c_str();
        sei.lpDirectory = workDir.empty() ? nullptr : workDir.c_str();
        sei.nShow = SW_SHOWDEFAULT;
        ShellExecuteExW(&sei);
        if (SUCCEEDED(hrCo)) CoUninitialize();
    });
}

void DockModule::UnpinItem(size_t index) {
    if (!m_ctx) {
        return;
    }
    const auto& items = m_window.Items();
    if (index >= items.size()) {
        return;
    }
    const auto item = items[index];
    if (item.kind == DockItemKind::PinnedApp && item.configIndex >= 0) {
        auto& pinned = m_ctx->ConfigMgr().Config().pinnedApps;
        size_t ci = static_cast<size_t>(item.configIndex);
        if (ci < pinned.size()) {
            const auto removed = pinned[ci];
            const std::wstring exeLower = ExtractExeNameLower(removed.path);
            if (!exeLower.empty()) {
                m_dismissedRunningExes.insert(exeLower);
            }
            pinned.erase(pinned.begin() + static_cast<std::ptrdiff_t>(ci));
            m_ctx->Icons().Evict(removed.path, removed.iconPath, removed.iconIndex);
            m_ctx->ConfigMgr().Save();
            RebuildItems();
            RefreshRunningIndicators();
        }
    } else if (item.kind == DockItemKind::RunningApp) {
        const std::wstring key = !item.groupKey.empty() ? item.groupKey : ExtractExeNameLower(item.targetPath);
        if (!key.empty()) {
            m_dismissedRunningExes.insert(key);
        }
        RefreshRunningIndicators();
    } else if (item.kind == DockItemKind::PinnedFolder && item.configIndex >= 0) {
        auto& folders = m_ctx->ConfigMgr().Config().pinnedFolders;
        size_t ci = static_cast<size_t>(item.configIndex);
        if (ci < folders.size()) {
            const auto removed = folders[ci];
            folders.erase(folders.begin() + static_cast<std::ptrdiff_t>(ci));
            m_ctx->Icons().Evict(removed.path, removed.iconPath, removed.iconIndex);
            m_ctx->ConfigMgr().Save();
            RebuildItems();
        }
    } else if (item.kind == DockItemKind::Launchpad) {
        m_ctx->ConfigMgr().Config().dockShowLaunchpad = false;
        m_ctx->ConfigMgr().Save();
        RebuildItems();
    } else if (item.kind == DockItemKind::Settings) {
        m_ctx->ConfigMgr().Config().dockShowSettings = false;
        m_ctx->ConfigMgr().Save();
        RebuildItems();
    } else if (item.kind == DockItemKind::ControlCenter) {
        m_ctx->ConfigMgr().Config().dockShowControlCenter = false;
        m_ctx->ConfigMgr().Save();
        RebuildItems();
    } else if (item.kind == DockItemKind::RecycleBin) {
        m_ctx->ConfigMgr().Config().dockShowRecycleBin = false;
        m_ctx->ConfigMgr().Save();
        RebuildItems();
    }
}

void DockModule::RestoreBuiltinIcons() {
    if (!m_ctx) {
        return;
    }
    auto& cfg = m_ctx->ConfigMgr().Config();
    cfg.dockShowLaunchpad = true;
    cfg.dockShowSettings = true;
    cfg.dockShowControlCenter = true;
    cfg.dockShowRecycleBin = true;
    m_ctx->ConfigMgr().Save();
    RebuildItems();
    RefreshRunningIndicators();
}

void DockModule::PinRunningApp(size_t index) {
    if (!m_ctx) {
        return;
    }
    const auto& items = m_window.Items();
    if (index >= items.size() || items[index].kind != DockItemKind::RunningApp) {
        return;
    }
    DockAppItem newItem;
    newItem.name = items[index].name;
    newItem.path = items[index].targetPath;
    m_dismissedRunningExes.erase(ExtractExeNameLower(newItem.path));
    m_ctx->ConfigMgr().Config().pinnedApps.push_back(std::move(newItem));
    m_ctx->ConfigMgr().Save();
    RebuildItems();
    RefreshRunningIndicators();
}

void DockModule::MovePinnedItem(size_t index, bool moveLeft) {
    if (!m_ctx) {
        return;
    }
    const auto& items = m_window.Items();
    if (index >= items.size()) {
        return;
    }
    const auto& item = items[index];
    if (item.kind == DockItemKind::PinnedApp && item.configIndex >= 0) {
        auto& pinned = m_ctx->ConfigMgr().Config().pinnedApps;
        size_t ci = static_cast<size_t>(item.configIndex);
        if (moveLeft && ci > 0 && ci < pinned.size()) {
            std::swap(pinned[ci], pinned[ci - 1]);
            m_ctx->ConfigMgr().Save();
            RebuildItems();
        } else if (!moveLeft && ci + 1 < pinned.size()) {
            std::swap(pinned[ci], pinned[ci + 1]);
            m_ctx->ConfigMgr().Save();
            RebuildItems();
        }
    } else if (item.kind == DockItemKind::PinnedFolder && item.configIndex >= 0) {
        auto& folders = m_ctx->ConfigMgr().Config().pinnedFolders;
        size_t ci = static_cast<size_t>(item.configIndex);
        if (moveLeft && ci > 0 && ci < folders.size()) {
            std::swap(folders[ci], folders[ci - 1]);
            m_ctx->ConfigMgr().Save();
            RebuildItems();
        } else if (!moveLeft && ci + 1 < folders.size()) {
            std::swap(folders[ci], folders[ci + 1]);
            m_ctx->ConfigMgr().Save();
            RebuildItems();
        }
    }
}

void DockModule::AddAppViaDialog() {
    wchar_t fileBuf[4096]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.lpstrFilter = L"应用程序与快捷方式 (*.exe;*.lnk;*.bat;*.cmd)\0*.exe;*.lnk;*.bat;*.cmd\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = static_cast<DWORD>(std::size(fileBuf));
    ofn.lpstrTitle = L"选择要固定到 Dock 的应用";
    ofn.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_ALLOWMULTISELECT | OFN_NODEREFERENCELINKS;

    if (!GetOpenFileNameW(&ofn)) {
        return;
    }

    std::vector<std::wstring> paths;
    const wchar_t* p = fileBuf;
    std::wstring first = p;
    p += first.size() + 1;
    if (*p == L'\0') {
        paths.push_back(std::move(first));
    } else {
        while (*p != L'\0') {
            std::wstring name = p;
            p += name.size() + 1;
            paths.push_back((std::filesystem::path(first) / name).wstring());
        }
    }
    if (!paths.empty()) {
        for (const auto& path : paths) {
            m_dismissedRunningExes.erase(ExtractExeNameLower(path));
        }
        PinDroppedFiles(paths);
    }
}

void DockModule::AddFolderViaDialog() {
    Microsoft::WRL::ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))) || !dlg) {
        return;
    }
    DWORD opts = 0;
    if (SUCCEEDED(dlg->GetOptions(&opts))) {
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    }
    dlg->SetTitle(L"选择要固定到 Dock 的文件夹");
    if (SUCCEEDED(dlg->Show(nullptr))) {
        Microsoft::WRL::ComPtr<IShellItem> item;
        if (SUCCEEDED(dlg->GetResult(&item)) && item) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                std::vector<std::wstring> paths{ std::wstring(path) };
                CoTaskMemFree(path);
                PinDroppedFiles(paths);
            }
        }
    }
}

void DockModule::ReorderItem(size_t fromIndex, size_t toIndex) {
    // 保留给右键菜单/键盘微调用：单步交换立即落盘
    if (!m_ctx) {
        return;
    }
    auto& items = m_window.Items();
    if (fromIndex >= items.size() || toIndex >= items.size() || fromIndex == toIndex) {
        return;
    }
    if (items[fromIndex].kind != items[toIndex].kind) {
        return;
    }
    CommitItemOrder();
}

void DockModule::CommitItemOrder() {
    if (!m_ctx) {
        return;
    }
    auto& items = m_window.Items();
    auto& cfg = m_ctx->ConfigMgr().Config();

    // 按"当前视觉顺序"整体重建固定列表。拖动过程中只在松手时调用一次，
    // 中途不碰磁盘，避免每跨一个图标就写一次 config.json 把拖动卡死。
    // 关键点：运行中但未固定的应用被拖到某个位置后，会顺手固定进去，
    // 否则它没有配置项可存，刷新一下就弹回原位（就是"松手又回到原位置"）。
    std::vector<decltype(cfg.pinnedApps)::value_type> rebuiltApps;
    std::vector<decltype(cfg.pinnedFolders)::value_type> rebuiltFolders;
    rebuiltApps.reserve(items.size());
    rebuiltFolders.reserve(items.size());

    bool promotedAny = false;
    for (auto& it : items) {
        if (it.kind == DockItemKind::PinnedApp && it.configIndex >= 0 &&
            static_cast<size_t>(it.configIndex) < cfg.pinnedApps.size()) {
            rebuiltApps.push_back(cfg.pinnedApps[static_cast<size_t>(it.configIndex)]);
        } else if (it.kind == DockItemKind::RunningApp) {
            // 拖到位就固定，位置即最终位置
            decltype(cfg.pinnedApps)::value_type entry{};
            entry.name = it.name;
            entry.path = it.targetPath;
            rebuiltApps.push_back(std::move(entry));
            promotedAny = true;
        } else if (it.kind == DockItemKind::PinnedFolder && it.configIndex >= 0 &&
                   static_cast<size_t>(it.configIndex) < cfg.pinnedFolders.size()) {
            rebuiltFolders.push_back(cfg.pinnedFolders[static_cast<size_t>(it.configIndex)]);
        }
    }

    bool changed = promotedAny;
    if (rebuiltApps.size() != cfg.pinnedApps.size()) {
        changed = true;
    } else {
        for (size_t i = 0; i < rebuiltApps.size(); ++i) {
            if (rebuiltApps[i].path != cfg.pinnedApps[i].path) {
                changed = true;
                break;
            }
        }
    }
    if (rebuiltFolders.size() != cfg.pinnedFolders.size()) {
        changed = true;
    } else {
        for (size_t i = 0; i < rebuiltFolders.size(); ++i) {
            if (rebuiltFolders[i].path != cfg.pinnedFolders[i].path) {
                changed = true;
                break;
            }
        }
    }

    if (!changed) {
        return;
    }

    cfg.pinnedApps = std::move(rebuiltApps);
    cfg.pinnedFolders = std::move(rebuiltFolders);

    // 被提升的图标改成固定项，并把所有人的配置下标重新对齐到新数组
    size_t appSlot = 0;
    size_t folderSlot = 0;
    for (auto& it : items) {
        if (it.kind == DockItemKind::PinnedApp && it.configIndex >= 0) {
            it.configIndex = static_cast<int>(appSlot++);
        } else if (it.kind == DockItemKind::RunningApp) {
            it.kind = DockItemKind::PinnedApp;
            it.configIndex = static_cast<int>(appSlot++);
        } else if (it.kind == DockItemKind::PinnedFolder && it.configIndex >= 0) {
            it.configIndex = static_cast<int>(folderSlot++);
        }
    }

    m_ctx->ConfigMgr().Save();
}

void DockModule::EmptyRecycleBin() {
    SHEmptyRecycleBinW(nullptr, nullptr, 0);
    RefreshRecycleBinState();
}

void DockModule::PinDroppedFiles(const std::vector<std::wstring>& paths, int insertAtPinnedIndex) {
    if (!m_ctx) {
        return;
    }
    auto& pinned = m_ctx->ConfigMgr().Config().pinnedApps;
    auto& folders = m_ctx->ConfigMgr().Config().pinnedFolders;
    bool addedAny = false;
    size_t insertPos = (insertAtPinnedIndex >= 0 && static_cast<size_t>(insertAtPinnedIndex) <= pinned.size())
        ? static_cast<size_t>(insertAtPinnedIndex)
        : pinned.size();

    for (const auto& filePath : paths) {
        DWORD attrs = GetFileAttributesW(filePath.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            std::wstring newLower = filePath;
            std::transform(newLower.begin(), newLower.end(), newLower.begin(), [](wchar_t c) {
                return static_cast<wchar_t>(std::towlower(c));
            });
            bool dup = false;
            for (const auto& f : folders) {
                std::wstring fl = f.path;
                std::transform(fl.begin(), fl.end(), fl.begin(), [](wchar_t c) {
                    return static_cast<wchar_t>(std::towlower(c));
                });
                if (fl == newLower) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                DockAppItem folder;
                folder.name = std::filesystem::path(filePath).filename().wstring();
                if (folder.name.empty()) {
                    folder.name = filePath;
                }
                folder.path = filePath;
                folders.push_back(std::move(folder));
                addedAny = true;
            }
            continue;
        }

        ResolvedAppInfo info;
        if (filePath.rfind(L"shell:AppsFolder\\", 0) == 0) {
            info.targetPath = filePath;
            info.iconPath = filePath;
            info.iconIndex = 0;
            const size_t sep = filePath.find_last_of(L"\\!");
            info.displayName = (sep != std::wstring::npos && sep + 1 < filePath.size())
                ? filePath.substr(sep + 1) : filePath;
        } else if (!IconCache::ResolveDroppedFile(filePath, info)) {
            continue;
        }

        DockAppItem candidate;
        candidate.name = info.displayName;
        candidate.path = info.targetPath;
        candidate.args = info.args;
        candidate.iconPath = info.iconPath;
        candidate.iconIndex = info.iconIndex;
        const std::wstring newAppKey = ComputePinnedGroupKey(candidate);

        // 统一按复合 AppKey 判重（支持 Muse 等 PWA 与普通 Chrome 共存并独立拖入）
        int existingIdx = -1;
        for (size_t i = 0; i < pinned.size(); ++i) {
            const std::wstring existKey = ComputePinnedGroupKey(pinned[i]);
            if (PinnedMatchesRunningKey(existKey, newAppKey) || PinnedMatchesRunningKey(newAppKey, existKey)) {
                existingIdx = static_cast<int>(i);
                break;
            }
        }

        if (existingIdx >= 0) {
            // 已存在则移动到目标插入位置（去重校验 + 顺序调整）
            size_t fromIdx = static_cast<size_t>(existingIdx);
            size_t targetIdx = std::min(insertPos, pinned.size() - 1);
            if (fromIdx != targetIdx) {
                DockAppItem moved = std::move(pinned[fromIdx]);
                pinned.erase(pinned.begin() + static_cast<std::ptrdiff_t>(fromIdx));
                targetIdx = std::min(targetIdx, pinned.size());
                pinned.insert(pinned.begin() + static_cast<std::ptrdiff_t>(targetIdx), std::move(moved));
                addedAny = true;
            }
            ++insertPos;
        } else {
            m_dismissedRunningExes.erase(ExtractExeNameLower(info.targetPath));
            DockAppItem item;
            item.name = std::move(info.displayName);
            item.path = std::move(info.targetPath);
            item.args = std::move(info.args);
            item.iconPath = std::move(info.iconPath);
            item.iconIndex = info.iconIndex;
            insertPos = std::min(insertPos, pinned.size());
            pinned.insert(pinned.begin() + static_cast<std::ptrdiff_t>(insertPos), std::move(item));
            ++insertPos;
            addedAny = true;
        }
    }

    if (addedAny) {
        m_ctx->ConfigMgr().Save();
        RebuildItems();
        RefreshRunningIndicators();
    }
}

std::wstring DockModule::ExtractExeNameLower(const std::wstring& fullPath) {
    std::wstring name = std::filesystem::path(fullPath).filename().wstring();
    std::transform(name.begin(), name.end(), name.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(std::towlower(c));
    });
    return name;
}

HWND DockModule::FindRunningWindowForExe(const std::wstring& exeNameLower) {
    WindowMatchQuery query;
    query.targetExeLower = exeNameLower;
    EnumWindows(&EnumFindWindowProc, reinterpret_cast<LPARAM>(&query));
    return query.matchedHwnd;
}

} // namespace lg
