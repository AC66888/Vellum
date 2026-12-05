#include "modules/dock/DockModule.h"
#include "core/AppContext.h"
#include "core/IconCache.h"

#include <commdlg.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <wrl/client.h>
#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <unordered_map>
#include <unordered_set>

namespace lg {

namespace {

struct WindowMatchQuery {
    std::wstring targetExeLower;
    HWND matchedHwnd = nullptr;
};

struct RunningEnumState {
    std::unordered_set<std::wstring> runningExes;
    std::unordered_map<std::wstring, std::wstring> exeToFullPath;
    std::vector<std::wstring> orderedExes;
};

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
        std::transform(filename.begin(), filename.end(), filename.begin(), [](wchar_t c) {
            return static_cast<wchar_t>(std::towlower(c));
        });
        outExeLower = std::move(filename);
        ok = !outExeLower.empty();
    }
    CloseHandle(hProc);
    return ok;
}

bool IsIgnoredSystemHostExe(const std::wstring& exeLower) {
    return exeLower == L"explorer.exe" ||
           exeLower == L"liquidglass.exe" ||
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
    std::wstring fullPath, exeLower;
    if (GetWindowProcessInfo(hwnd, fullPath, exeLower)) {
        st->runningExes.insert(exeLower);
        if (!st->exeToFullPath.contains(exeLower)) {
            st->exeToFullPath[exeLower] = std::move(fullPath);
            st->orderedExes.push_back(exeLower);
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
    if (ctx.ConfigMgr().Config().dockEnabled) {
        SetEnabled(true);
    }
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
        cb.onAddAppDialog = [this]() { AddAppViaDialog(); };
        cb.onAddFolderDialog = [this]() { AddFolderViaDialog(); };
        cb.onEmptyRecycleBin = [this]() { EmptyRecycleBin(); };
        cb.onRestoreBuiltins = [this]() { RestoreBuiltinIcons(); };
        cb.onHoverEntered = [this]() { RefreshRecycleBinState(); };
        cb.onFilesDropped = [this](const std::vector<std::wstring>& paths, int insertAt) { PinDroppedFiles(paths, insertAt); };
        if (m_window.Create(*m_ctx, std::move(cb))) {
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

void DockModule::ApplyAppearanceConfig() {
    m_window.ApplyAppearanceConfig();
}

void DockModule::Shutdown() {
    m_window.Destroy();
    m_runningUnpinned.clear();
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

void DockModule::OnDisplayChanged() {
    m_window.RefreshDisplayGeometry();
}

void DockModule::OnDeviceLost() {
    m_window.OnDeviceLost();
}

void DockModule::OnDeviceRestored() {
    m_window.OnDeviceRestored();
    RebuildItems();
    RefreshRunningIndicators();
}

bool DockModule::OnRenderFrame(float dt) {
    return m_window.StepAndRender(dt);
}

void DockModule::RefreshRecycleBinState() {
    SHQUERYRBINFO rbInfo{};
    rbInfo.cbSize = sizeof(rbInfo);
    bool hasItems = false;
    if (SUCCEEDED(SHQueryRecycleBinW(nullptr, &rbInfo))) {
        hasItems = (rbInfo.i64NumItems > 0);
    }
    if (hasItems != m_recycleBinHasItems) {
        m_recycleBinHasItems = hasItems;
        auto& items = m_window.Items();
        for (auto& item : items) {
            if (item.kind == DockItemKind::RecycleBin) {
                item.builtin = m_recycleBinHasItems ? DockBuiltinIcon::RecycleBinFull : DockBuiltinIcon::RecycleBinEmpty;
                item.name = m_recycleBinHasItems ? L"回收站（有项目）" : L"回收站（空）";
                if (m_ctx) {
                    m_ctx->RequestFrame();
                }
                break;
            }
        }
    }
}

void DockModule::RebuildItems() {
    if (!m_ctx || !m_window.IsCreated()) {
        return;
    }

    ID2D1DeviceContext* d2d = m_window.DeviceContext();
    IWICImagingFactory* wic = m_ctx->Graphics().WICFactory();
    const auto& cfg = m_ctx->ConfigMgr().Config();

    std::vector<DockIconViewModel> viewModels;
    viewModels.reserve(1 + cfg.pinnedApps.size() + m_runningUnpinned.size() + cfg.pinnedFolders.size() + 3);

    const UINT iconPx = std::clamp(
        static_cast<UINT>(std::lround(96.0f * m_window.DpiScale())),
        128u,
        160u);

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
        vm.kind = DockItemKind::RunningApp;
        vm.section = 0;
        vm.configIndex = static_cast<int>(i);
        vm.isRunning = true;
        auto bmp = m_ctx->Icons().GetIconBitmap(d2d, wic, app.fullPath, L"", 0, iconPx);
        vm.bitmap = bmp.Get();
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
    if (!m_ctx || !m_window.IsCreated()) {
        return;
    }

    RunningEnumState st;
    EnumWindows(&EnumRunningAppsProc, reinterpret_cast<LPARAM>(&st));

    const auto& pinned = m_ctx->ConfigMgr().Config().pinnedApps;
    std::unordered_set<std::wstring> pinnedExes;
    pinnedExes.reserve(pinned.size());
    for (const auto& p : pinned) {
        pinnedExes.insert(ExtractExeNameLower(p.path));
    }

    // 若被用户手动移除的应用已彻底关闭，则清除其临时屏蔽记录（下次重开可正常显示）
    for (auto it = m_dismissedRunningExes.begin(); it != m_dismissedRunningExes.end(); ) {
        if (!st.runningExes.contains(*it)) {
            it = m_dismissedRunningExes.erase(it);
        } else {
            ++it;
        }
    }

    // 关键：保持已有运行中应用的槽位顺序完全稳定（绝不随点击切换窗口 Z 序重排或挤掉已有图标）
    std::vector<RunningUnpinnedApp> nextUnpinned;
    std::unordered_set<std::wstring> keptExes;
    nextUnpinned.reserve(12);
    for (const auto& cur : m_runningUnpinned) {
        if (!st.runningExes.contains(cur.exeLower) ||
            pinnedExes.contains(cur.exeLower) ||
            m_dismissedRunningExes.contains(cur.exeLower)) {
            continue;
        }
        keptExes.insert(cur.exeLower);
        nextUnpinned.push_back(cur);
    }

    // 仅将新启动且未固定、未屏蔽的应用追加到末尾（上限提升至 12 个）
    for (const auto& exeLower : st.orderedExes) {
        if (nextUnpinned.size() >= 12) {
            break;
        }
        if (keptExes.contains(exeLower) ||
            pinnedExes.contains(exeLower) ||
            m_dismissedRunningExes.contains(exeLower) ||
            IsIgnoredSystemHostExe(exeLower)) {
            continue;
        }
        auto it = st.exeToFullPath.find(exeLower);
        if (it == st.exeToFullPath.end() || it->second.empty()) {
            continue;
        }
        RunningUnpinnedApp entry;
        entry.fullPath = it->second;
        entry.exeLower = exeLower;
        entry.name = std::filesystem::path(it->second).stem().wstring();
        keptExes.insert(exeLower);
        nextUnpinned.push_back(std::move(entry));
    }

    bool unpinnedChanged = (nextUnpinned.size() != m_runningUnpinned.size());
    if (!unpinnedChanged) {
        for (size_t i = 0; i < nextUnpinned.size(); ++i) {
            if (nextUnpinned[i].exeLower != m_runningUnpinned[i].exeLower) {
                unpinnedChanged = true;
                break;
            }
        }
    }

    if (unpinnedChanged) {
        m_runningUnpinned = std::move(nextUnpinned);
        RebuildItems();
    }

    auto& items = m_window.Items();
    bool changed = false;
    for (auto& item : items) {
        if (item.kind != DockItemKind::PinnedApp) {
            continue;
        }
        std::wstring exeLower = ExtractExeNameLower(item.targetPath);
        bool isRunning = false;
        if (exeLower == L"explorer.exe") {
            isRunning = (FindWindowW(L"CabinetWClass", nullptr) != nullptr);
        } else {
            isRunning = st.runningExes.contains(exeLower);
        }
        if (item.isRunning != isRunning) {
            item.isRunning = isRunning;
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
        ShellExecuteW(nullptr, L"open", L"shell:RecycleBinFolder", nullptr, nullptr, SW_SHOWNORMAL);
        return;
    case DockItemKind::PinnedFolder:
        ShellExecuteW(nullptr, L"open", item.targetPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return;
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
        HWND targetHwnd = nullptr;
        if (exeLower == L"explorer.exe") {
            targetHwnd = FindWindowW(L"CabinetWClass", nullptr);
        } else {
            targetHwnd = FindRunningWindowForExe(exeLower);
        }

        if (targetHwnd) {
            if (IsIconic(targetHwnd)) {
                ShowWindow(targetHwnd, SW_RESTORE);
            }
            SetForegroundWindow(targetHwnd);
            return;
        }
    }

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.lpVerb = L"open";
    sei.lpFile = launchPath.c_str();
    sei.lpParameters = launchArgs.empty() ? nullptr : launchArgs.c_str();
    sei.nShow = SW_SHOWNORMAL;
    ShellExecuteExW(&sei);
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
        const std::wstring exeLower = ExtractExeNameLower(item.targetPath);
        if (!exeLower.empty()) {
            m_dismissedRunningExes.insert(exeLower);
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
    if (!m_ctx) {
        return;
    }
    auto& items = m_window.Items();
    if (fromIndex >= items.size() || toIndex >= items.size()) {
        return;
    }
    // DockWindow 已将 items[fromIndex] 与 items[toIndex] 交换完毕，此处同步配置数组与 configIndex
    auto& a = items[fromIndex];
    auto& b = items[toIndex];
    if (a.kind != b.kind || a.configIndex < 0 || b.configIndex < 0) {
        return;
    }
    if (a.kind == DockItemKind::PinnedApp) {
        auto& pinned = m_ctx->ConfigMgr().Config().pinnedApps;
        size_t ia = static_cast<size_t>(a.configIndex);
        size_t ib = static_cast<size_t>(b.configIndex);
        if (ia < pinned.size() && ib < pinned.size()) {
            std::swap(pinned[ia], pinned[ib]);
            std::swap(a.configIndex, b.configIndex);
            m_ctx->ConfigMgr().Save();
        }
    } else if (a.kind == DockItemKind::PinnedFolder) {
        auto& folders = m_ctx->ConfigMgr().Config().pinnedFolders;
        size_t ia = static_cast<size_t>(a.configIndex);
        size_t ib = static_cast<size_t>(b.configIndex);
        if (ia < folders.size() && ib < folders.size()) {
            std::swap(folders[ia], folders[ib]);
            std::swap(a.configIndex, b.configIndex);
            m_ctx->ConfigMgr().Save();
        }
    }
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
        if (!IconCache::ResolveDroppedFile(filePath, info)) {
            continue;
        }

        std::wstring newLower = info.targetPath;
        std::transform(newLower.begin(), newLower.end(), newLower.begin(), [](wchar_t c) {
            return static_cast<wchar_t>(std::towlower(c));
        });

        bool duplicate = false;
        for (const auto& existing : pinned) {
            std::wstring existLower = existing.path;
            std::transform(existLower.begin(), existLower.end(), existLower.begin(), [](wchar_t c) {
                return static_cast<wchar_t>(std::towlower(c));
            });
            if (existLower == newLower) {
                duplicate = true;
                break;
            }
        }

        if (!duplicate) {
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
