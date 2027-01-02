#include "modules/statusbar/StatusBarInternal.h"

namespace lg::statusbar_internal {


// 自绘任务栏用：判断一个窗口是否该出现在任务栏上
bool IsBarAppWindow(HWND hwnd) {
    if (!IsWindowVisible(hwnd)) {
        return false;
    }
    if (GetWindow(hwnd, GW_OWNER) != nullptr) {
        return false;
    }
    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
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

bool GetBarProcessInfo(HWND hwnd, std::wstring& outFullPath, std::wstring& outExeLower) {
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
        std::wstring name = std::filesystem::path(path).filename().wstring();
        std::transform(name.begin(), name.end(), name.begin(), [](wchar_t c) {
            return static_cast<wchar_t>(std::towlower(c));
        });
        outExeLower = std::move(name);
        ok = !outExeLower.empty();
    }
    CloseHandle(hProc);
    return ok;
}

bool IsBarIgnoredExe(const std::wstring& exeLower) {
    // 移除 applicationframehost.exe 黑名单，使 UWP / Modern 应用（设置/商店/计算器/照片等）完整上栏
    return exeLower == L"explorer.exe" ||
           exeLower == L"liquidglass.exe" ||
           exeLower == L"vellum.exe" ||
           exeLower == L"textinputhost.exe" ||
           exeLower == L"searchhost.exe" ||
           exeLower == L"shellexperiencehost.exe" ||
           exeLower == L"startmenuexperiencehost.exe" ||
           exeLower == L"lockapp.exe";
}

// 递归查找 ApplicationFrameWindow 内部承载的真实 UWP CoreWindow 进程（提取真实 exe 路径与标题）
bool ResolveUwpChildProcess(HWND frameHwnd, std::wstring& outFullPath, std::wstring& outExeLower) {
    struct Ctx {
        DWORD framePid = 0;
        std::wstring fullPath;
        std::wstring exeLower;
    } ctx{};
    GetWindowThreadProcessId(frameHwnd, &ctx.framePid);
    EnumChildWindows(frameHwnd, [](HWND child, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        DWORD pid = 0;
        GetWindowThreadProcessId(child, &pid);
        if (pid != 0 && pid != c->framePid) {
            std::wstring fp, exe;
            if (GetBarProcessInfo(child, fp, exe) && !IsBarIgnoredExe(exe)) {
                c->fullPath = std::move(fp);
                c->exeLower = std::move(exe);
                return FALSE;
            }
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    if (!ctx.exeLower.empty()) {
        outFullPath = std::move(ctx.fullPath);
        outExeLower = std::move(ctx.exeLower);
        return true;
    }
    return false;
}

void ReadWindowAppIdentity(HWND hwnd, std::wstring& outAumidLower, std::wstring& outRelaunchIcon) {
    outAumidLower.clear();
    outRelaunchIcon.clear();
    if (!hwnd) {
        return;
    }
    Microsoft::WRL::ComPtr<IPropertyStore> store;
    if (FAILED(SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(&store))) || !store) {
        return;
    }
    PROPVARIANT pv{};
    PropVariantInit(&pv);
    if (SUCCEEDED(store->GetValue(PKEY_AppUserModel_ID, &pv))) {
        if (pv.vt == VT_LPWSTR && pv.pwszVal && pv.pwszVal[0] != L'\0') {
            outAumidLower = pv.pwszVal;
            std::transform(outAumidLower.begin(), outAumidLower.end(), outAumidLower.begin(), [](wchar_t c) {
                return static_cast<wchar_t>(std::towlower(c));
            });
        }
        PropVariantClear(&pv);
    }
    PropVariantInit(&pv);
    if (SUCCEEDED(store->GetValue(PKEY_AppUserModel_RelaunchIconResource, &pv))) {
        if (pv.vt == VT_LPWSTR && pv.pwszVal && pv.pwszVal[0] != L'\0') {
            outRelaunchIcon = pv.pwszVal;
        }
        PropVariantClear(&pv);
    }
}

bool IsDedicatedPwaAppId(const std::wstring& aumidLower, const std::wstring& exeLower) {
    if (aumidLower.empty()) {
        return false;
    }
    if (aumidLower.find(L"_crx_") != std::wstring::npos ||
        aumidLower.find(L"_app_") != std::wstring::npos ||
        aumidLower.find(L"webapp") != std::wstring::npos ||
        aumidLower.find(L"pwa") != std::wstring::npos) {
        return true;
    }
    // Chrome / Edge / Brave 的独立应用模式窗口均带有非默认浏览器 AppUserModelID
    if (exeLower == L"chrome.exe") {
        return aumidLower != L"chrome" && aumidLower.rfind(L"chrome.", 0) == 0;
    }
    if (exeLower == L"msedge.exe") {
        return aumidLower != L"msedge" && aumidLower.rfind(L"msedge", 0) == 0;
    }
    if (exeLower == L"brave.exe") {
        return aumidLower != L"brave" && aumidLower.rfind(L"brave", 0) == 0;
    }
    return false;
}

Microsoft::WRL::ComPtr<ID2D1Bitmap1> ExtractIconForWindowGroup(
    ID2D1DeviceContext* d2d,
    IWICImagingFactory* wic,
    IconCache& icons,
    HWND sampleHwnd,
    const std::wstring& relaunchIcon,
    const std::wstring& fullPath,
    bool preferWindowIcon) {
    // 1. 优先解析 PKEY_AppUserModel_RelaunchIconResource（如 PWA 专属 .ico 或资源路径）
    if (!relaunchIcon.empty()) {
        std::wstring spec = relaunchIcon;
        if (!spec.empty() && spec.front() == L'@') {
            spec.erase(spec.begin());
        }
        int iconIdx = 0;
        const size_t comma = spec.rfind(L',');
        if (comma != std::wstring::npos) {
            iconIdx = _wtoi(spec.c_str() + comma + 1);
            spec.resize(comma);
        }
        if (!spec.empty() && spec.front() == L'"' && spec.back() == L'"' && spec.size() >= 2) {
            spec = spec.substr(1, spec.size() - 2);
        }
        wchar_t expanded[MAX_PATH]{};
        if (ExpandEnvironmentStringsW(spec.c_str(), expanded, MAX_PATH) > 0) {
            spec = expanded;
        }
        if (!spec.empty() && PathFileExistsW(spec.c_str())) {
            auto bmp = icons.GetIconBitmap(d2d, wic, spec, spec, iconIdx, 96);
            if (bmp) {
                return bmp;
            }
        }
    }

    // 2. 对 PWA / 独立 AppUserModelID 窗口，仅使用零阻塞 GetClassLongPtrW 取窗口图标（严禁在 UI 线程调用 SendMessageTimeoutW 跨进程阻塞）
    if (preferWindowIcon && sampleHwnd && IsWindow(sampleHwnd)) {
        HICON hIcon = reinterpret_cast<HICON>(GetClassLongPtrW(sampleHwnd, GCLP_HICON));
        if (!hIcon) {
            hIcon = reinterpret_cast<HICON>(GetClassLongPtrW(sampleHwnd, GCLP_HICONSM));
        }
        if (hIcon) {
            auto bmp = icons.CreateBitmapFromHIcon(d2d, wic, hIcon, 96);
            if (bmp) {
                return bmp;
            }
        }
    }

    // 3. 回退到可执行文件高清图标提取
    return icons.GetIconBitmap(d2d, wic, fullPath, fullPath, 0, 96);
}


BOOL CALLBACK EnumBarAppsProc(HWND hwnd, LPARAM lParam) {
    if (!IsBarAppWindow(hwnd)) {
        return TRUE;
    }
    // 精确过滤非当前虚拟桌面的窗口（IVirtualDesktopManager）
    static thread_local Microsoft::WRL::ComPtr<IVirtualDesktopManager> s_vdm;
    static thread_local bool s_vdmTried = false;
    if (!s_vdmTried) {
        s_vdmTried = true;
        CoCreateInstance(CLSID_VirtualDesktopManager, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&s_vdm));
    }
    if (s_vdm) {
        BOOL onCurDesktop = TRUE;
        if (SUCCEEDED(s_vdm->IsWindowOnCurrentVirtualDesktop(hwnd, &onCurDesktop)) && !onCurDesktop) {
            return TRUE;
        }
    }

    auto* st = reinterpret_cast<BarEnumState*>(lParam);
    std::wstring fullPath, exeLower;
    if (!GetBarProcessInfo(hwnd, fullPath, exeLower)) {
        return TRUE;
    }
    bool isUwpHost = false;
    if (exeLower == L"applicationframehost.exe") {
        // 解析 UWP 真实宿主子进程；若为挂起空壳窗（无子进程）则忽略
        if (!ResolveUwpChildProcess(hwnd, fullPath, exeLower)) {
            return TRUE;
        }
        isUwpHost = true;
    }
    if (exeLower == L"explorer.exe") {
        wchar_t cls[64]{};
        if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) == 0 || wcscmp(cls, L"CabinetWClass") != 0) {
            return TRUE;
        }
    } else if (IsBarIgnoredExe(exeLower)) {
        return TRUE;
    }

    std::wstring aumidLower, relaunchIcon;
    ReadWindowAppIdentity(hwnd, aumidLower, relaunchIcon);
    const bool isPwa = IsDedicatedPwaAppId(aumidLower, exeLower);
    const std::wstring groupKey = (isPwa || (isUwpHost && !aumidLower.empty()))
        ? (L"aumid:" + aumidLower)
        : exeLower;

    auto& grp = st->groups[groupKey];
    if (grp.windows.empty()) {
        st->orderedKeys.push_back(groupKey);
        grp.groupKey = groupKey;
        grp.exeLower = exeLower;
        grp.fullPath = std::move(fullPath);
        grp.relaunchIcon = std::move(relaunchIcon);
        grp.isDedicatedPwa = isPwa || isUwpHost;
    } else if (grp.relaunchIcon.empty() && !relaunchIcon.empty()) {
        grp.relaunchIcon = std::move(relaunchIcon);
    }
    grp.windows.push_back(hwnd);
    return TRUE;
}


// 读当前用户真实的 Windows 任务栏固定项：
// %AppData%\Microsoft\Internet Explorer\Quick Launch\User Pinned\TaskBar\*.lnk
// 解析每个 .lnk 的真实目标与图标位置，替代配置里写死的假应用列表。
// 后台异步扫描 + 内存缓存，杜绝在 UI 线程每 5 秒同步扫磁盘/COM 阻塞 200ms+。
static std::mutex g_pinnedCacheMutex;
static std::vector<DockAppItem> g_pinnedCache;
static std::atomic<int> g_pinnedCacheState{ 0 }; // 0=未扫, 1=后台扫描中, 2=就绪

void TriggerAsyncPinnedTaskbarScan(HWND notifyHwnd) {
    int expected = 0;
    if (!g_pinnedCacheState.compare_exchange_strong(expected, 1)) {
        return;
    }
    WorkerPool::Instance().Post([notifyHwnd]() {
        HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        std::vector<DockAppItem> scanned;
        PWSTR appData = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appData)) && appData) {
            std::wstring dir = appData;
            CoTaskMemFree(appData);
            dir += L"\\Microsoft\\Internet Explorer\\Quick Launch\\User Pinned\\TaskBar";

            WIN32_FIND_DATAW fd{};
            HANDLE find = FindFirstFileW((dir + L"\\*.lnk").c_str(), &fd);
            if (find != INVALID_HANDLE_VALUE) {
                Microsoft::WRL::ComPtr<IShellLinkW> link;
                if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) {
                    do {
                        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                            continue;
                        }
                        const std::wstring lnkPath = dir + L"\\" + fd.cFileName;
                        Microsoft::WRL::ComPtr<IPersistFile> file;
                        if (FAILED(link.As(&file)) || FAILED(file->Load(lnkPath.c_str(), STGM_READ))) {
                            continue;
                        }
                        wchar_t target[MAX_PATH]{};
                        WIN32_FIND_DATAW targetInfo{};
                        link->GetPath(target, MAX_PATH, &targetInfo, SLGP_RAWPATH);
                        wchar_t args[MAX_PATH]{};
                        link->GetArguments(args, MAX_PATH);
                        wchar_t iconPath[MAX_PATH]{};
                        int iconIndex = 0;
                        link->GetIconLocation(iconPath, MAX_PATH, &iconIndex);

                        DockAppItem app{};
                        std::wstring name = fd.cFileName;
                        const size_t dot = name.rfind(L".lnk");
                        if (dot != std::wstring::npos) {
                            name = name.substr(0, dot);
                        }
                        app.name = name;
                        app.path = (target[0] != L'\0') ? std::wstring(target) : lnkPath;
                        app.args = args;
                        app.iconPath = iconPath;
                        app.iconIndex = iconIndex;
                        if (!app.path.empty()) {
                            scanned.push_back(std::move(app));
                        }
                    } while (FindNextFileW(find, &fd));
                }
                FindClose(find);
            }
        }
        {
            std::lock_guard<std::mutex> lk(g_pinnedCacheMutex);
            g_pinnedCache = std::move(scanned);
        }
        g_pinnedCacheState.store(2, std::memory_order_release);
        if (SUCCEEDED(hrCo)) {
            CoUninitialize();
        }
        if (notifyHwnd && IsWindow(notifyHwnd)) {
            PostMessageW(notifyHwnd, WM_APP + 219, 0, 0);
        }
    });
}

void AppendUserPinnedTaskbar(std::vector<DockAppItem>& out, HWND notifyHwnd) {
    if (g_pinnedCacheState.load(std::memory_order_acquire) == 2) {
        std::lock_guard<std::mutex> lk(g_pinnedCacheMutex);
        out = g_pinnedCache;
        return;
    }
    TriggerAsyncPinnedTaskbarScan(notifyHwnd);
}


} // namespace lg::statusbar_internal

namespace lg {
using namespace statusbar_internal;

void StatusBarModule::HandleShellWindowDestroyed(HWND hwnd) {
    if (!hwnd || m_isDraggingBarItem) return;
    bool changed = false;
    for (auto it = m_barItems.begin(); it != m_barItems.end(); ) {
        if (it->isStart || it->onRightSide) {
            ++it;
            continue;
        }
        auto& wins = it->windows;
        const size_t before = wins.size();
        wins.erase(std::remove(wins.begin(), wins.end(), hwnd), wins.end());
        if (wins.size() != before) {
            changed = true;
            it->hwnd = wins.empty() ? nullptr : wins.front();
            if (wins.empty() && !it->isPinned) {
                it = m_barItems.erase(it);
                continue;
            }
        }
        ++it;
    }
    if (changed) {
        if (m_hoverItem >= static_cast<int>(m_barItems.size())) m_hoverItem = -1;
        m_itemHoverT.assign(m_barItems.size(), 0.0f);
        m_itemOffsetX.assign(m_barItems.size(), 0.0f);
        m_barDirty = true;
        m_hitRgnPendingSync = true;
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
    }
}

void StatusBarModule::TriggerAsyncBarRefresh() {
    if (!m_glassBgHwnd || !m_barMode || m_isDraggingBarItem) return;
    bool expected = false;
    if (!m_asyncBarRefreshInFlight || !m_asyncBarRefreshInFlight->compare_exchange_strong(expected, true)) {
        return;
    }
    auto inFlight = m_asyncBarRefreshInFlight;
    HWND targetHwnd = m_glassBgHwnd;
    const bool posted = WorkerPool::Instance().Post([inFlight, targetHwnd]() {
        HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        auto* st = new BarEnumState();
        EnumWindows(&EnumBarAppsProc, reinterpret_cast<LPARAM>(st));
        // 对独立 PWA（如 Muse）在后台线程安全执行 WM_GETICON（30ms 超时）抓取真实图标副本，0ms 阻塞 UI 线程
        for (auto& [k, grp] : st->groups) {
            if (grp.isDedicatedPwa && !grp.windows.empty()) {
                HWND hw = grp.windows.front();
                HICON hIcon = nullptr;
                DWORD_PTR res = 0;
                if (SendMessageTimeoutW(hw, WM_GETICON, ICON_BIG, 0, SMTO_ABORTIFHUNG, 30, &res) && res != 0) {
                    hIcon = reinterpret_cast<HICON>(res);
                }
                if (!hIcon && SendMessageTimeoutW(hw, WM_GETICON, ICON_SMALL2, 0, SMTO_ABORTIFHUNG, 30, &res) && res != 0) {
                    hIcon = reinterpret_cast<HICON>(res);
                }
                if (hIcon) {
                    grp.pwaIconCopy = CopyIcon(hIcon);
                }
            }
        }
        if (SUCCEEDED(hrCo)) CoUninitialize();
        inFlight->store(false, std::memory_order_release);
        if (!targetHwnd || !IsWindow(targetHwnd) ||
            !PostMessageW(targetHwnd, kMsgBarSnapshotReady, 0, reinterpret_cast<LPARAM>(st))) {
            for (auto& [k, grp] : st->groups) {
                if (grp.pwaIconCopy) DestroyIcon(grp.pwaIconCopy);
            }
            delete st;
        }
    });
    if (!posted) {
        inFlight->store(false, std::memory_order_release);
    }
}

void StatusBarModule::ApplyBarSnapshot(void* rawState) {
    std::unique_ptr<BarEnumState> stPtr(static_cast<BarEnumState*>(rawState));
    if (!stPtr || !m_ctx || !m_d2dContext || m_isDraggingBarItem) {
        if (stPtr) {
            for (auto& [k, grp] : stPtr->groups) {
                if (grp.pwaIconCopy) DestroyIcon(grp.pwaIconCopy);
            }
        }
        return;
    }
    BarEnumState& st = *stPtr;
    Microsoft::WRL::ComPtr<ID2D1Image> prevTarget;
    m_d2dContext->GetTarget(&prevTarget);
    m_d2dContext->SetTarget(nullptr);

    auto normalizeKey = [](const std::wstring& path) -> std::wstring {
        std::wstring k = path;
        std::transform(k.begin(), k.end(), k.begin(), [](wchar_t c) {
            return static_cast<wchar_t>(std::towlower(c));
        });
        return k;
    };

    m_barItems.clear();
    {
        BarItem start;
        start.isStart = true;
        m_barItems.push_back(std::move(start));
    }

    std::vector<DockAppItem> realPinned;
    AppendUserPinnedTaskbar(realPinned, m_glassBgHwnd);
    const auto& pinned = realPinned.empty() ? m_ctx->ConfigMgr().Config().pinnedApps : realPinned;

    std::vector<BarItem> appItems;
    appItems.reserve(pinned.size() + st.orderedKeys.size());
    std::unordered_set<std::wstring> consumedGroupKeys;

    for (const auto& pin : pinned) {
        if (pin.path.empty()) continue;
        BarItem item;
        item.isPinned = true;
        item.fullPath = pin.path;
        item.exe = std::filesystem::path(pin.path).filename().wstring();
        std::wstring exeLower = normalizeKey(item.exe);
        item.normKey = normalizeKey(pin.path);

        auto git = st.groups.find(exeLower);
        if (git != st.groups.end() && !git->second.isDedicatedPwa && !git->second.windows.empty()) {
            item.windows = git->second.windows;
            item.hwnd = item.windows.front();
            consumedGroupKeys.insert(exeLower);
        }
        item.icon = m_ctx->Icons().GetIconBitmap(
            m_d2dContext.Get(), m_ctx->Graphics().WICFactory(),
            pin.path, pin.iconPath.empty() ? pin.path : pin.iconPath, pin.iconIndex, 96);
        appItems.push_back(std::move(item));
    }

    bool needPwaRecheck = false;
    for (const auto& groupKey : st.orderedKeys) {
        if (consumedGroupKeys.contains(groupKey)) continue;
        auto git = st.groups.find(groupKey);
        if (git == st.groups.end() || git->second.windows.empty()) continue;
        auto& grp = git->second;
        BarItem item;
        item.isPwa = grp.isDedicatedPwa;
        item.windows = grp.windows;
        item.hwnd = grp.windows.front();
        item.fullPath = grp.fullPath;
        item.exe = std::filesystem::path(grp.fullPath).filename().wstring();
        item.normKey = grp.isDedicatedPwa ? grp.groupKey : normalizeKey(grp.fullPath);

        if (grp.isDedicatedPwa) {
            // 严格按 AppKey（groupKey）独立缓存，绝不与 Chrome 共享缓存！
            auto cached = m_ctx->Icons().GetCachedByAppKey(grp.groupKey);
            if (!cached && !grp.relaunchIcon.empty()) {
                cached = ExtractIconForWindowGroup(
                    m_d2dContext.Get(), m_ctx->Graphics().WICFactory(),
                    m_ctx->Icons(), item.hwnd, grp.relaunchIcon, L"", false);
                if (cached) m_ctx->Icons().PutCachedByAppKey(grp.groupKey, cached);
            }
            if (!cached && grp.pwaIconCopy) {
                cached = m_ctx->Icons().CreateBitmapFromHIcon(
                    m_d2dContext.Get(), m_ctx->Graphics().WICFactory(), grp.pwaIconCopy, 96);
                if (cached) m_ctx->Icons().PutCachedByAppKey(grp.groupKey, cached);
            }
            if (!cached) {
                needPwaRecheck = true;
                cached = m_ctx->Icons().GetIconBitmap(
                    m_d2dContext.Get(), m_ctx->Graphics().WICFactory(), grp.fullPath, grp.fullPath, 0, 96);
            }
            item.icon = cached;
        } else {
            item.icon = ExtractIconForWindowGroup(
                m_d2dContext.Get(), m_ctx->Graphics().WICFactory(),
                m_ctx->Icons(), item.hwnd, grp.relaunchIcon, grp.fullPath, false);
        }
        if (grp.pwaIconCopy) {
            DestroyIcon(grp.pwaIconCopy);
            grp.pwaIconCopy = nullptr;
        }
        appItems.push_back(std::move(item));
    }

    const auto& savedOrder = m_ctx->ConfigMgr().Config().taskbarOrder;
    if (!savedOrder.empty()) {
        std::unordered_map<std::wstring, size_t> rank;
        for (size_t i = 0; i < savedOrder.size(); ++i) {
            rank[ConfigManager::Utf8ToWide(savedOrder[i])] = i;
        }
        std::stable_sort(appItems.begin(), appItems.end(), [&](const BarItem& a, const BarItem& b) {
            const auto ia = rank.find(a.normKey);
            const auto ib = rank.find(b.normKey);
            const size_t ra = (ia != rank.end()) ? ia->second : SIZE_MAX;
            const size_t rb = (ib != rank.end()) ? ib->second : SIZE_MAX;
            return ra < rb;
        });
    }
    for (auto& it : appItems) {
        m_barItems.push_back(std::move(it));
    }
    if (m_hoverItem >= static_cast<int>(m_barItems.size())) {
        m_hoverItem = -1;
    }
    m_d2dContext->SetTarget(prevTarget.Get());

    // 托盘区占位项（由 DrawTrayMorph 独家绘制）
    {
        BarItem bat; bat.trayGlyph = 3; bat.onRightSide = true; m_barItems.push_back(std::move(bat));
        BarItem vol; vol.trayGlyph = 1; vol.onRightSide = true; m_barItems.push_back(std::move(vol));
        BarItem net; net.trayGlyph = 2; net.onRightSide = true; m_barItems.push_back(std::move(net));
        BarItem ime; ime.trayGlyph = 4; ime.onRightSide = true; m_barItems.push_back(std::move(ime));
    }
    if (m_itemOffsetX.size() != m_barItems.size()) {
        m_itemOffsetX.assign(m_barItems.size(), 0.0f);
    }
    if (m_itemHoverT.size() != m_barItems.size()) {
        m_itemHoverT.assign(m_barItems.size(), 0.0f);
    }
    m_barDirty = true;
    RenderBarFrame();
    SyncBarHitWindow(true);

    if (needPwaRecheck && m_pwaRecheckCount < 3 && m_glassBgHwnd) {
        ++m_pwaRecheckCount;
        SetTimer(m_glassBgHwnd, kTimerPwaIconRecheck, 500, nullptr);
    } else if (!needPwaRecheck) {
        m_pwaRecheckCount = 0;
    }
}

void StatusBarModule::RefreshBarItems() {
    TriggerAsyncBarRefresh();
    return;
    // legacy sync path disabled (0ms UI blocking)
    if (!m_ctx || !m_d2dContext || m_isDraggingBarItem) {
        return;
    }
    BarEnumState st;
    EnumWindows(&EnumBarAppsProc, reinterpret_cast<LPARAM>(&st));

    // 建图标位图时 context 不能处于 TARGET 状态——那样 CreateBitmap 会失败，
    // 结果就是任务栏永远是空的。这里临时解除 target，建完再挂回去。
    Microsoft::WRL::ComPtr<ID2D1Image> prevTarget;
    m_d2dContext->GetTarget(&prevTarget);
    m_d2dContext->SetTarget(nullptr);

    auto normalizeKey = [](const std::wstring& path) -> std::wstring {
        std::wstring k = path;
        std::transform(k.begin(), k.end(), k.begin(), [](wchar_t c) {
            return static_cast<wchar_t>(std::towlower(c));
        });
        return k;
    };

    m_barItems.clear();

    // 最左侧开始键（锁定在索引 0，不可拖动也不可被挤走）
    {
        BarItem start;
        start.isStart = true;
        m_barItems.push_back(std::move(start));
    }

    // 先排固定应用（优先用后台扫描缓存的 Windows 真实固定项；未就绪时退回配置列表）
    std::vector<DockAppItem> realPinned;
    AppendUserPinnedTaskbar(realPinned, m_glassBgHwnd);
    const auto& pinned = realPinned.empty()
        ? m_ctx->ConfigMgr().Config().pinnedApps
        : realPinned;

    std::vector<BarItem> appItems;
    appItems.reserve(pinned.size() + st.orderedKeys.size());
    std::unordered_set<std::wstring> consumedGroupKeys;

    for (const auto& pin : pinned) {
        if (pin.path.empty()) {
            continue;
        }
        BarItem item;
        item.fullPath = pin.path;
        item.exe = std::filesystem::path(pin.path).filename().wstring();
        std::wstring exeLower = normalizeKey(item.exe);
        item.normKey = normalizeKey(pin.path);

        // 仅匹配非 PWA 的同进程窗口组（PWA 如 Muse 带有独立 aumid: 键，不会被错误并入 Chrome）
        auto git = st.groups.find(exeLower);
        if (git != st.groups.end() && !git->second.isDedicatedPwa && !git->second.windows.empty()) {
            item.windows = git->second.windows;
            item.hwnd = item.windows.front();
            consumedGroupKeys.insert(exeLower);
        }
        item.icon = m_ctx->Icons().GetIconBitmap(
            m_d2dContext.Get(),
            m_ctx->Graphics().WICFactory(),
            pin.path,
            pin.iconPath.empty() ? pin.path : pin.iconPath,
            pin.iconIndex,
            96);
        appItems.push_back(std::move(item));
    }

    // 再补上运行中但未固定的应用与独立 PWA 应用（如 Muse）
    for (const auto& groupKey : st.orderedKeys) {
        if (consumedGroupKeys.contains(groupKey)) {
            continue;
        }
        auto git = st.groups.find(groupKey);
        if (git == st.groups.end() || git->second.windows.empty()) {
            continue;
        }
        const auto& grp = git->second;
        BarItem item;
        item.windows = grp.windows;
        item.hwnd = grp.windows.front();
        item.fullPath = grp.fullPath;
        item.exe = std::filesystem::path(grp.fullPath).filename().wstring();
        item.normKey = grp.isDedicatedPwa ? grp.groupKey : normalizeKey(grp.fullPath);
        item.icon = ExtractIconForWindowGroup(
            m_d2dContext.Get(),
            m_ctx->Graphics().WICFactory(),
            m_ctx->Icons(),
            item.hwnd,
            grp.relaunchIcon,
            grp.fullPath,
            grp.isDedicatedPwa);
        appItems.push_back(std::move(item));
    }

    // 按用户在 config.json 中持久化的 taskbarOrder 进行稳定排序
    const auto& savedOrder = m_ctx->ConfigMgr().Config().taskbarOrder;
    if (!savedOrder.empty()) {
        std::unordered_map<std::wstring, size_t> rankMap;
        rankMap.reserve(savedOrder.size());
        for (size_t idx = 0; idx < savedOrder.size(); ++idx) {
            rankMap[ConfigManager::Utf8ToWide(savedOrder[idx])] = idx;
        }
        std::stable_sort(appItems.begin(), appItems.end(), [&](const BarItem& a, const BarItem& b) {
            auto ia = rankMap.find(a.normKey);
            auto ib = rankMap.find(b.normKey);
            const size_t ra = (ia != rankMap.end()) ? ia->second : SIZE_MAX;
            const size_t rb = (ib != rankMap.end()) ? ib->second : SIZE_MAX;
            return ra < rb;
        });
    }

    for (auto& app : appItems) {
        m_barItems.push_back(std::move(app));
    }

    if (m_hoverItem >= static_cast<int>(m_barItems.size())) {
        m_hoverItem = -1;
    }

    // 把渲染目标挂回去，后续绘制才能继续
    m_d2dContext->SetTarget(prevTarget.Get());

    // 托盘区占位项（由 DrawTrayMorph 独家绘制）
    {
        BarItem bat;
        bat.trayGlyph = 3;
        bat.onRightSide = true;
        m_barItems.push_back(std::move(bat));
        BarItem vol;
        vol.trayGlyph = 1;
        vol.onRightSide = true;
        m_barItems.push_back(std::move(vol));
        BarItem net;
        net.trayGlyph = 2;
        net.onRightSide = true;
        m_barItems.push_back(std::move(net));
        BarItem ime;
        ime.trayGlyph = 4;
        ime.onRightSide = true;
        m_barItems.push_back(std::move(ime));
    }

    if (m_itemOffsetX.size() != m_barItems.size()) {
        m_itemOffsetX.assign(m_barItems.size(), 0.0f);
    }

    m_barDirty = true;
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

void StatusBarModule::SaveTaskbarOrder() {
    if (!m_ctx) {
        return;
    }
    auto& order = m_ctx->ConfigMgr().Config().taskbarOrder;
    order.clear();
    for (size_t i = 1; i < m_barItems.size(); ++i) {
        if (!m_barItems[i].onRightSide && !m_barItems[i].isStart && !m_barItems[i].normKey.empty()) {
            order.push_back(ConfigManager::WideToUtf8(m_barItems[i].normKey));
        }
    }
    m_ctx->ConfigMgr().Save();
}

int StatusBarModule::HitTestBarItem(float dipX, float dipY) const {
    for (int i = 0; i < static_cast<int>(m_barItems.size()); ++i) {
        if (m_barItems[i].onRightSide) {
            continue;
        }
        const D2D1_RECT_F& r = m_barItems[i].rect;
        if (r.right - r.left <= 0.5f) {
            continue;
        }
        if (dipX >= r.left && dipX <= r.right && dipY >= r.top && dipY <= r.bottom) {
            return i;
        }
    }
    return -1;
}

bool StatusBarModule::PointInRightIsland(int screenX, int screenY) const {
    const RECT& r = m_rightPillScreen;
    if (r.right - r.left <= 2) {
        return false;
    }
    return screenX >= r.left && screenX <= r.right
        && screenY >= r.top && screenY <= r.bottom;
}
void StatusBarModule::ActivateSingleWindow(HWND target) {
    WindowPreviewPopup::ForceActivateWindowAsync(target);
}

void StatusBarModule::ActivateBarItem(int index) {
    if (index < 0 || index >= static_cast<int>(m_barItems.size())) {
        return;
    }
    // 开始键：始终原样模拟按下 Win 键打开原生 Windows 开始菜单，绝不与启动台冲突
    if (m_barItems[index].isStart) {
        HidePreviewWindow();
        HideDuoQuickPopup();
        keybd_event(VK_LWIN, 0, 0, 0);
        keybd_event(VK_LWIN, 0, KEYEVENTF_KEYUP, 0);
        return;
    }

    // 清理已关闭的失效窗口句柄
    auto& wins = m_barItems[index].windows;
    wins.erase(std::remove_if(wins.begin(), wins.end(), [](HWND h) {
        return !h || !IsWindow(h);
    }), wins.end());
    m_barItems[index].hwnd = wins.empty() ? nullptr : wins.front();

    // 多窗口应用（>=2）：点击直接切换全局单例 DWM 实时画面预览浮窗供精准选窗
    if (wins.size() >= 2) {
        if (m_ctx && m_ctx->Preview().IsVisible() &&
            m_ctx->Preview().CurrentOwner() == this && m_previewAppIdx == index) {
            HidePreviewWindow();
        } else {
            ShowPreviewForItem(index);
        }
        return;
    }

    HidePreviewWindow();
    HWND target = m_barItems[index].hwnd;
    const std::wstring path = m_barItems[index].fullPath;
    if (!target) {
        // 固定的应用还没启动或缩到托盘（如微信），先收起开始菜单再异步拉起，绝不阻塞 UI 主线程
        if (m_ctx && SystemEventMonitor::IsStartMenuOrSearchWindow(GetForegroundWindow())) {
            m_ctx->Monitor().HoldWinSummon();
        }
        WindowPreviewPopup::ForceActivateWindowAsync(nullptr, path);
        return;
    }
    // 单窗口应用：若已是当前前台窗口则先清理缩略图再发送 SC_MINIMIZE 优雅最小化（保留最大化标志）
    if (target == GetForegroundWindow() && !IsIconic(target)) {
        if (m_ctx) {
            m_ctx->Preview().OnTargetWindowMinimizedOrDestroyed(target);
        }
        WindowPreviewPopup::MinimizeWindowReliably(target);
        return;
    }
    if (m_ctx && SystemEventMonitor::IsStartMenuOrSearchWindow(GetForegroundWindow())) {
        m_ctx->Monitor().HoldWinSummon();
    }
    WindowPreviewPopup::ForceActivateWindowAsync(target, path);
}

} // namespace lg
