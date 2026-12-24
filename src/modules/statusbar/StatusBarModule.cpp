#include "modules/statusbar/StatusBarModule.h"
#include "modules/statusbar/TraySpyProtocol.h"
#include "core/AppContext.h"
#include "core/ClickAuditLog.h"
#include "core/DesktopHelper.h"
#include "core/GlassBackdrop.h"

#include <UIAutomation.h>
#include <dwmapi.h>
#include <propkey.h>
#include <propsys.h>
#include <shellapi.h>
#include <windowsx.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shellscalingapi.h>
#include <tlhelp32.h>
#pragma comment(lib, "Shcore.lib")
#pragma comment(lib, "OleAut32.lib")
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cwctype>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace lg {

namespace {

constexpr wchar_t kTaskbarGlassBgClass[] = L"LiquidGlassTaskbarGlassBg";
constexpr wchar_t kRestoreEventName[] = L"Local\\LiquidGlass_TaskbarTap_Restore_Event";

inline void ApplyFramelessDwmAttributes(HWND hwnd) {
    if (!hwnd) {
        return;
    }
    const COLORREF noBorder = 0xFFFFFFFEu; // DWMWA_COLOR_NONE
    DwmSetWindowAttribute(hwnd, 34 /*DWMWA_BORDER_COLOR*/, &noBorder, sizeof(noBorder));
    const DWORD noRound = 1u; // DWMWCP_DONOTROUND
    DwmSetWindowAttribute(hwnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &noRound, sizeof(noRound));
}

// 精确求值 cubic-bezier(x1, y1, x2, y2)，用于 Duo 长尾减速曲线 (0.22, 1.0, 0.36, 1.0)
inline float CubicBezierEase(float x, float x1, float y1, float x2, float y2) {
    x = std::clamp(x, 0.0f, 1.0f);
    if (x <= 0.0f) return 0.0f;
    if (x >= 1.0f) return 1.0f;
    float t = x;
    for (int i = 0; i < 5; ++i) {
        const float mt = 1.0f - t;
        const float cx = 3.0f * mt * mt * t * x1 + 3.0f * mt * t * t * x2 + t * t * t;
        const float dx = 3.0f * mt * mt * x1 + 6.0f * mt * t * (x2 - x1) + 3.0f * t * t * (1.0f - x2);
        if (std::fabs(dx) < 1e-5f) break;
        t = std::clamp(t - (cx - x) / dx, 0.0f, 1.0f);
    }
    const float mt = 1.0f - t;
    return std::clamp(3.0f * mt * mt * t * y1 + 3.0f * mt * t * t * y2 + t * t * t, 0.0f, 1.0f);
}

// 与 TaskbarTap.cpp 保持完全一致
constexpr CLSID kTaskbarTapClsid = {
    0x8f4d2a19, 0x6c3e, 0x4b8f, { 0x9a, 0x21, 0x7e, 0x5c, 0x4d, 0x1b, 0x3f, 0x09 }
};

using InitializeXamlDiagnosticsExFn = HRESULT(WINAPI*)(
    LPCWSTR endPointName,
    DWORD pid,
    LPCWSTR wszDllXamlDiagnostics,
    LPCWSTR wszTAPDllName,
    CLSID tapClsid,
    LPCWSTR wszInitializationData);

// 让原生任务栏背景透明。玻璃层是贴在 Shell_TrayWnd 下方的，
// 不把系统任务栏底色去掉，用户看到的永远是系统默认的浅色块，玻璃完全被盖住。
// state: 0=NORMAL 1=BLURBEHIND 2=TRANSPARENTGRADIENT 3=ACCENTBLURBEHIND 4=ACRYLICBLURBEHIND
inline void SetTaskbarAccentState(HWND hwnd, int state, DWORD gradientColor) {
    using SetWindowCompositionAttributeFn = BOOL(WINAPI*)(HWND, void*);
    static SetWindowCompositionAttributeFn fn = nullptr;
    static bool resolved = false;
    if (!resolved) {
        resolved = true;
        fn = reinterpret_cast<SetWindowCompositionAttributeFn>(
            GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute"));
    }
    if (!fn || !hwnd) {
        return;
    }
    struct AccentPolicy {
        int accentState;
        int accentFlags;
        DWORD gradientColor;
        int animationId;
    } policy{ state, 2, gradientColor, 0 };
    struct WinCompAttrData {
        int attribute;
        void* data;
        ULONG sizeOfData;
    } data{ 19 /*WCA_ACCENT_POLICY*/, &policy, sizeof(policy) };
    fn(hwnd, &data);
}

// Win11 还要把任务栏自己的 Mica/云母底撤掉，否则透明政策会被它重新铺一层底色
inline void ClearTaskbarBackdrop(HWND hwnd) {
    if (!hwnd) {
        return;
    }
    const int backdropNone = 1;  // DWMSBT_NONE
    DwmSetWindowAttribute(hwnd, 38 /*DWMWA_SYSTEMBACKDROP_TYPE*/, &backdropNone, sizeof(backdropNone));
}

void SetTaskbarAccent(HWND hwnd, int accentState, DWORD gradientColor, int accentFlags) {
    if (!hwnd) {
        return;
    }
    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    if (!hUser32) {
        return;
    }
    auto setCompAttr = reinterpret_cast<GlassBackdrop::SetWindowCompositionAttributeFn>(
        GetProcAddress(hUser32, "SetWindowCompositionAttribute"));
    if (!setCompAttr) {
        return;
    }
    GlassBackdrop::ACCENT_POLICY policy{};
    policy.AccentState = accentState;
    policy.AccentFlags = accentFlags;
    policy.GradientColor = gradientColor;
    policy.AnimationId = 0;

    GlassBackdrop::WINDOWCOMPOSITIONATTRIBDATA data{};
    data.Attrib = GlassBackdrop::WCA_ACCENT_POLICY;
    data.pvData = &policy;
    data.cbData = sizeof(policy);
    setCompAttr(hwnd, &data);
}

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
    return exeLower == L"explorer.exe" ||
           exeLower == L"liquidglass.exe" ||
           exeLower == L"applicationframehost.exe" ||
           exeLower == L"textinputhost.exe" ||
           exeLower == L"searchhost.exe" ||
           exeLower == L"shellexperiencehost.exe" ||
           exeLower == L"startmenuexperiencehost.exe" ||
           exeLower == L"lockapp.exe";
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

struct BarWindowGroup {
    std::wstring groupKey;      // aumid:<id>（PWA 独立）或 exeLower（常规/微信多开归并）
    std::wstring exeLower;
    std::wstring fullPath;
    std::wstring relaunchIcon;
    bool isDedicatedPwa = false;
    HICON pwaIconCopy = nullptr; // 后台线程通过 WM_GETICON(30ms) 拿到的独立 PWA 图标副本
    std::vector<HWND> windows;
};

struct BarEnumState {
    std::vector<std::wstring> orderedKeys;
    std::unordered_map<std::wstring, BarWindowGroup> groups;
};

BOOL CALLBACK EnumBarAppsProc(HWND hwnd, LPARAM lParam) {
    if (!IsBarAppWindow(hwnd)) {
        return TRUE;
    }
    auto* st = reinterpret_cast<BarEnumState*>(lParam);
    std::wstring fullPath, exeLower;
    if (!GetBarProcessInfo(hwnd, fullPath, exeLower)) {
        return TRUE;
    }
    if (exeLower == L"explorer.exe") {
        // 允许文件资源管理器真实文件夹窗口（CabinetWClass）参与合并计数与 DWM 实时预览
        wchar_t cls[64]{};
        if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) == 0 || wcscmp(cls, L"CabinetWClass") != 0) {
            return TRUE;
        }
    } else if (IsBarIgnoredExe(exeLower)) {
        return TRUE;
    }

    // 优先读取 PKEY_AppUserModel_ID：Chrome/Edge PWA（如 Muse）独立成组，不再误并入浏览器；
    // 无独立 PWA AppID 的应用（如微信多开）仍按 exeLower 归并，保留多窗口角标与实时预览。
    std::wstring aumidLower, relaunchIcon;
    ReadWindowAppIdentity(hwnd, aumidLower, relaunchIcon);
    const bool isPwa = IsDedicatedPwaAppId(aumidLower, exeLower);
    const std::wstring groupKey = isPwa ? (L"aumid:" + aumidLower) : exeLower;

    auto& grp = st->groups[groupKey];
    if (grp.windows.empty()) {
        st->orderedKeys.push_back(groupKey);
        grp.groupKey = groupKey;
        grp.exeLower = exeLower;
        grp.fullPath = std::move(fullPath);
        grp.relaunchIcon = std::move(relaunchIcon);
        grp.isDedicatedPwa = isPwa;
    } else if (grp.relaunchIcon.empty() && !relaunchIcon.empty()) {
        grp.relaunchIcon = std::move(relaunchIcon);
    }
    grp.windows.push_back(hwnd);
    return TRUE;
}

std::wstring PrepareLiveTapDllPath() {
    wchar_t exePath[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0) {
        return {};
    }
    std::filesystem::path srcDll = std::filesystem::path(exePath).parent_path() / L"TaskbarTap.dll";
    std::error_code ec;
    if (!std::filesystem::exists(srcDll, ec)) {
        return {};
    }

    // 按文件大小与修改时间戳命名热更新副本，避免 explorer.exe 锁定旧版 DLL 导致新版无法生效
    PWSTR localAppData = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) && localAppData) {
        std::filesystem::path liveDir = std::filesystem::path(localAppData) / L"LiquidGlass";
        CoTaskMemFree(localAppData);
        std::filesystem::create_directories(liveDir, ec);

        // 清理未锁定的旧版 TaskbarTap_*.dll
        for (const auto& entry : std::filesystem::directory_iterator(liveDir, ec)) {
            const auto name = entry.path().filename().wstring();
            if (name.rfind(L"TaskbarTap_", 0) == 0 && entry.path().extension() == L".dll") {
                DeleteFileW(entry.path().c_str());
            }
        }

        WIN32_FILE_ATTRIBUTE_DATA fad{};
        unsigned long long stamp = 0;
        if (GetFileAttributesExW(srcDll.c_str(), GetFileExInfoStandard, &fad)) {
            stamp = (static_cast<unsigned long long>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                    fad.ftLastWriteTime.dwLowDateTime;
        }
        wchar_t verName[64]{};
        swprintf_s(verName, L"TaskbarTap_%llx.dll", stamp);
        std::filesystem::path dstDll = liveDir / verName;
        if (!std::filesystem::exists(dstDll, ec)) {
            CopyFileW(srcDll.c_str(), dstDll.c_str(), FALSE);
        }
        if (std::filesystem::exists(dstDll, ec)) {
            return dstDll.wstring();
        }
    }
    return srcDll.wstring();
}

} // namespace

StatusBarModule::~StatusBarModule() {
    Shutdown();
}

bool StatusBarModule::Init(AppContext& ctx) {
    RefreshDpiScale();
    m_ctx = &ctx;
    m_isLightTheme = ctx.IsLightTheme();
    ctx.RegisterTransientPopupCloser(this, [this]() {
        HideDuoQuickPopup();
        HidePreviewWindow();
    });
    ctx.Media().AddListener(this, [this]() {
        if (!m_enabled || !m_barMode) return;
        m_barDirty = true;
        if (m_ctx) m_ctx->RequestFrame();
    });
    ctx.RegisterShellWindowListener(this, [this](UINT ev, HWND hwnd) {
        if (!m_enabled || !m_barMode || !m_glassBgHwnd) return;
        if (ev == HSHELL_WINDOWDESTROYED) {
            HandleShellWindowDestroyed(hwnd);
        } else if (ev == HSHELL_WINDOWCREATED) {
            SetTimer(m_glassBgHwnd, kTimerAsyncBarRefresh, 30, nullptr);
        } else if (ev == HSHELL_FLASH || ev == (HSHELL_REDRAW | 0x8000) ||
                   ev == HSHELL_WINDOWACTIVATED || ev == HSHELL_RUDEAPPACTIVATED) {
            m_barDirty = true;
            if (m_ctx) m_ctx->RequestFrame();
        }
    });
    ctx.SetStatusBarTopProvider([this]() -> int {
        if (!m_enabled || !m_barMode || m_fullscreenHidden || !m_glassBgHwnd) return 0;
        return m_bgWinY + static_cast<int>(std::lround(m_leftPillLocal.top * m_dpiScale));
    });
    ctx.RegisterScreenshotYieldHandler(this, [this](HWND shotHwnd) {
        if (!m_glassBgHwnd || m_fullscreenHidden) return;
        if (shotHwnd && IsWindow(shotHwnd)) {
            // 截图期间绝不隐藏 UI（无闪烁），仅将 Z 序让位于截图覆盖窗下方
            SetWindowPos(m_glassBgHwnd, shotHwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            if (m_barHitHwnd) {
                SetWindowPos(m_barHitHwnd, shotHwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
            if (m_duoHitHwnd) {
                SetWindowPos(m_duoHitHwnd, shotHwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
        } else if (m_barMode) {
            SetWindowPos(m_glassBgHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            if (m_barHitHwnd) {
                SetWindowPos(m_barHitHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
            if (m_duoHitHwnd) {
                SetWindowPos(m_duoHitHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
            if (m_previewHwnd && IsWindowVisible(m_previewHwnd)) {
                SetWindowPos(m_previewHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
        }
    });
    if (ctx.ConfigMgr().Config().statusBarEnabled) {
        SetEnabled(true);
    }
    return true;
}

void StatusBarModule::Shutdown() {
    if (m_ctx) {
        m_ctx->Media().RemoveListener(this);
        m_ctx->SetStatusBarTopProvider(nullptr);
        m_ctx->UnregisterShellWindowListener(this);
        m_ctx->UnregisterTransientPopupCloser(this);
        m_ctx->UnregisterScreenshotYieldHandler(this);
    }
    RestoreSystemTaskbars();
    DestroyGlassBackdrop();
    if (m_restoreEvent) {
        CloseHandle(m_restoreEvent);
        m_restoreEvent = nullptr;
    }
    m_enabled = false;
    // 退出时把原生任务栏恢复原样，避免留下一条透明任务栏
        {
        HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (tray) {
            SetTaskbarAccentState(tray, 0 /*ACCENT_NORMAL*/, 0);
            const int backdropAuto = 0;  // DWMSBT_AUTO
            DwmSetWindowAttribute(tray, 38, &backdropAuto, sizeof(backdropAuto));
        }
    }
    m_ctx = nullptr;
}

void StatusBarModule::SetEnabled(bool enabled) {
    if (!m_ctx) {
        return;
    }
    m_ctx->ConfigMgr().Config().statusBarEnabled = enabled;
    m_enabled = enabled;
    // 只有用户主动隐藏了系统任务栏（= 我们接管整条任务栏）时才建玻璃层。
    // 否则连窗口都不创建：默认状态下这条玻璃曾压在原生任务栏上，
    // 命中穿透不可靠，会出现"点不动、底色在黑白玻璃之间乱跳"。
    const bool takeOver = m_ctx->ConfigMgr().Config().hideSystemTaskbar;
    if (enabled && takeOver) {
        CreateGlassBackdrop();
        ApplyToSystemTaskbars();
    } else {
        RestoreSystemTaskbars();
        DestroyGlassBackdrop();
        m_ctx->TrimProcessMemory();
    }
    m_ctx->ConfigMgr().Save();
}

void StatusBarModule::AttachTaskbarTap(HWND trayHwnd) {
    if (!trayHwnd) {
        return;
    }
    DWORD explorerPid = 0;
    GetWindowThreadProcessId(trayHwnd, &explorerPid);
    if (explorerPid == 0) {
        return;
    }
    if (m_tapAttached && m_tapExplorerPid == explorerPid) {
        return;
    }

    if (!m_restoreEvent) {
        m_restoreEvent = CreateEventW(nullptr, TRUE, FALSE, kRestoreEventName);
    }
    if (m_restoreEvent) {
        ResetEvent(m_restoreEvent);
    }

    m_tapAttached = true;
    m_tapExplorerPid = explorerPid;
    // 将 DLL 拷贝与跨进程 XAML Diagnostics 注入全部移入后台线程，UI 主线程 0 阻塞
    std::thread([explorerPid]() {
        const std::wstring dllPath = PrepareLiveTapDllPath();
        if (dllPath.empty()) {
            return;
        }
        HMODULE hXaml = LoadLibraryW(L"Windows.UI.Xaml.dll");
        if (!hXaml) {
            return;
        }
        auto initDiag = reinterpret_cast<InitializeXamlDiagnosticsExFn>(
            GetProcAddress(hXaml, "InitializeXamlDiagnosticsEx"));
        if (initDiag) {
            initDiag(
                L"VisualDiagConnection1",
                explorerPid,
                L"",
                dllPath.c_str(),
                kTaskbarTapClsid,
                L"");
        }
        FreeLibrary(hXaml);
    }).detach();
}

void StatusBarModule::DetachTaskbarTap() {
    if (m_restoreEvent) {
        SetEvent(m_restoreEvent);
    } else if (HANDLE hEvt = OpenEventW(EVENT_MODIFY_STATE, FALSE, kRestoreEventName)) {
        SetEvent(hEvt);
        CloseHandle(hEvt);
    }
    m_tapAttached = false;
    m_tapExplorerPid = 0;
}

void StatusBarModule::ApplySingleTaskbar(HWND trayHwnd, bool isPrimary) {
    if (!trayHwnd || !IsWindowVisible(trayHwnd)) {
        return;
    }
    RECT rc{};
    if (!GetWindowRect(trayHwnd, &rc)) {
        return;
    }
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w <= 80 || h <= 20) {
        return;
    }

    // 0. hideSystemTaskbar 打开时真正隐藏原生任务栏窗口。
    // 只做透明化会让 Shell_TrayWnd 的边框和顶边细线继续显示，
    // 那就是胶囊左右两端看到的「半透明深灰矩形框 + 上下直线」。
    if (m_ctx && m_ctx->ConfigMgr().Config().hideSystemTaskbar) {
        // 异步隐藏，绝不阻塞主线程等 explorer 应答
        ShowWindowAsync(trayHwnd, SW_HIDE);
        return;
    }
    // 1. 清除可能残留的 GDI 裁剪区域（绝不对 Win11 XAML 任务栏施加 SetWindowRgn，防止 Explorer 线程阻塞）
    SetWindowRgn(trayHwnd, nullptr, TRUE);

    // 2. 移除 Win11 原生顶部灰线并令底层 DWM 保持全透明
    const COLORREF noBorder = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(trayHwnd, DWMWA_BORDER_COLOR, &noBorder, sizeof(noBorder));
    constexpr int kAccentTransparentGradient = 2;
    SetTaskbarAccent(trayHwnd, kAccentTransparentGradient, 0x00000000u, 2);

    // 3. 通过官方 XAML Diagnostics 桥接隐藏 XAML BackgroundFill / BackgroundStroke
    if (isPrimary) {
        AttachTaskbarTap(trayHwnd);

        // GetDpiForWindow 作用在 explorer 的 Shell_TrayWnd 上会被当成 96（跨进程窗口拿不到真实 DPI），
        // 于是整套 DIP 换算按 100% 算，而真实是 150%，胶囊和图标整体缩到三分之二。
        // 这里取系统 DPI，并优先用自己窗口的 DPI 做校准。
        UINT dpiRaw = 0;
        if (m_glassBgHwnd) {
            dpiRaw = GetDpiForWindow(m_glassBgHwnd);
        }
        if (dpiRaw == 0 || dpiRaw == 96) {
            // 退化到系统 DPI（150% 缩放下返回 144），足够定位与排布
            dpiRaw = GetDpiForSystem();
        }
        if (dpiRaw == 0) {
            dpiRaw = 96;
        }
        const float dpi = static_cast<float>(dpiRaw) / 96.0f;
        const int insetX = static_cast<int>(std::lround(12.0f * dpi));
        const int insetY = static_cast<int>(std::lround(3.0f * dpi));
        const int pillW = std::max(40, w - insetX * 2);
        const int pillH = std::max(20, h - insetY * 2);
        const int radiusPx = pillH / 2;

        HMONITOR hMon = MonitorFromWindow(trayHwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hMon, &mi)) {
            m_monitorRect = mi.rcMonitor;
        } else {
            m_monitorRect = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
        }

        m_dpiScale = dpi;   // 兼容旧路径，随后统一由 RefreshDpiScale 覆盖
        m_pillScreenRect.left = rc.left + insetX;
        m_pillScreenRect.top = rc.top + insetY;
        m_pillScreenRect.right = rc.left + insetX + pillW;
        m_pillScreenRect.bottom = rc.top + insetY + pillH;
        m_pillRadiusDip = static_cast<float>(radiusPx) / dpi;

        SyncAndRenderGlass(trayHwnd);
    }
}

void StatusBarModule::RestoreSingleTaskbar(HWND trayHwnd) {
    if (!trayHwnd) {
        return;
    }
    SetWindowRgn(trayHwnd, nullptr, TRUE);
    SetTaskbarAccent(trayHwnd, GlassBackdrop::ACCENT_DISABLED, 0, 0);
    const COLORREF defBorder = DWMWA_COLOR_DEFAULT;
    DwmSetWindowAttribute(trayHwnd, DWMWA_BORDER_COLOR, &defBorder, sizeof(defBorder));
}

void StatusBarModule::ApplyToSystemTaskbars() {
    if (!m_enabled || !m_ctx) {
        return;
    }
    UpdateBarMode();
    if (m_fullscreenHidden) {
        if (m_glassBgHwnd) {
            ShowWindow(m_glassBgHwnd, SW_HIDE);
        }
        return;
    }

    if (HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
        ApplySingleTaskbar(mainTray, true);
        // 后台异步挂载 TaskbarTap.dll（子类化 WM_COPYDATA 捕获真实后台托盘图标，零主线程阻塞）
        AttachTaskbarTap(mainTray);
        // 自绘接管模式下立刻首帧渲染并置顶，不再苦等定时器（16ms 内首帧呈现）
        if (m_barMode && m_glassBgHwnd) {
            SyncAndRenderGlass(mainTray);
        }
    } else if (m_barMode && m_glassBgHwnd) {
        SyncAndRenderGlass(nullptr);
    }
    HWND secTray = nullptr;
    while ((secTray = FindWindowExW(nullptr, secTray, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        ApplySingleTaskbar(secTray, false);
    }
}

void StatusBarModule::RestoreSystemTaskbars() {
    DetachTaskbarTap();
    if (HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
        RestoreSingleTaskbar(mainTray);
    }
    HWND secTray = nullptr;
    while ((secTray = FindWindowExW(nullptr, secTray, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        RestoreSingleTaskbar(secTray);
    }
}

bool StatusBarModule::CreateGlassBackdrop() {
    // 窗口建好后才能拿到 per-monitor DPI，Init 时窗口还不存在
    if (!m_ctx || m_glassBgHwnd) {
        return m_glassBgHwnd != nullptr;
    }
    HINSTANCE hInst = m_ctx->Instance();
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &StatusBarModule::GlassBgWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kTaskbarGlassBgClass;
    RegisterClassExW(&wc);

    // 纯渲染窗：WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT（严禁调 SetLayeredWindowAttributes），实现 100% 跨进程鼠标穿透
    m_glassBgHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT |
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kTaskbarGlassBgClass,
        L"LiquidGlassTaskbarGlassBg",
        WS_POPUP,
        0, 0, 100, 40,
        nullptr,
        nullptr,
        hInst,
        this);
    if (!m_glassBgHwnd) {
        return false;
    }
    ApplyFramelessDwmAttributes(m_glassBgHwnd);

    // 三岛精准碰撞窗：WS_EX_LAYERED + alpha=1（肉眼全透且 100% 接收点击）+ 三岛圆角并集 SetWindowRgn
    if (!m_barHitHwnd) {
        WNDCLASSEXW bhc{};
        bhc.cbSize = sizeof(bhc);
        bhc.lpfnWndProc = &StatusBarModule::BarHitWndProc;
        bhc.hInstance = hInst;
        bhc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        bhc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        bhc.lpszClassName = L"LiquidGlassStatusBarHit";
        RegisterClassExW(&bhc);
        m_barHitHwnd = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
            L"LiquidGlassStatusBarHit", L"", WS_POPUP,
            0, 0, 100, 40,
            nullptr, nullptr, hInst, this);
        if (m_barHitHwnd) {
            SetLayeredWindowAttributes(m_barHitHwnd, 0, 1, LWA_ALPHA);
        }
    }
    // 30ms 后触发后台硬件初始化与增量任务栏同步，确保 UI 首帧在 <16ms 内呈现
    SetTimer(m_glassBgHwnd, kTimerInitSync, 30, nullptr);
    // 自绘任务栏的走时与图标刷新，只在自绘模式真正跑起来时才需要
    m_barRefreshTick = GetTickCount64();
    // ===== 独立命中窗口：玻璃层是 WS_EX_TRANSPARENT，收不到任何鼠标消息，
    // 所以中岛点击交给一个只覆盖中岛区域、alpha=1 的隐形顶层窗口接管。
    if (!m_duoHitHwnd) {
        WNDCLASSEXW hc{};
        hc.cbSize = sizeof(hc);
        hc.lpfnWndProc = &StatusBarModule::DuoHitWndProc;
        hc.hInstance = hInst;
        hc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        hc.lpszClassName = L"LiquidGlassDuoHit";
        RegisterClassExW(&hc);
        m_duoHitHwnd = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
            L"LiquidGlassDuoHit", L"", WS_POPUP,
            0, 0, 78, 78,
            nullptr, nullptr, hInst, this);
        if (m_duoHitHwnd) {
            // alpha=1 肉眼不可见，但完整拦截鼠标；首帧就绪后再显示，防止空白期误拦截
            SetLayeredWindowAttributes(m_duoHitHwnd, 0, 1, LWA_ALPHA);
        }
    }
    SetTimer(m_glassBgHwnd, kTimerBarTick, 1000, nullptr);
    // 严禁在 UI 首帧前同步初始化 Core Audio / DDC/CI 亮度，延后到 kTimerInitSync 异步完成
    m_deferredHwInitDone = false;
    m_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    RefreshDpiScale();
    m_ctx->LogStartupMilestone("StatusBar_CreateBackdrop");
    return true;
}

void StatusBarModule::DestroyGlassBackdrop() {
    m_fullscreenWinPinned = false;
    if (m_fullscreenKeyHook) {
        UnhookWindowsHookEx(m_fullscreenKeyHook);
        m_fullscreenKeyHook = nullptr;
    }
    if (m_fullscreenDismissMouseHook) {
        UnhookWindowsHookEx(m_fullscreenDismissMouseHook);
        m_fullscreenDismissMouseHook = nullptr;
    }
    m_firstFrameReady = false;
    m_duoAnimating = false;
    m_duoAnimSettled = false;
    m_trackingLeave = false;
    m_duoLeaveAt = 0;
    m_isDraggingBarItem = false;
    m_dragItemIdx = -1;
    HideDuoQuickPopup();
    HideAeroPeek();
    HidePreviewWindow();
    UnregisterAppBar();
    m_brightness.Shutdown();
    m_audio.Shutdown();
    DesktopHelper::EndTempTrayAccess();
    if (m_glassBgHwnd) {
        KillTimer(m_glassBgHwnd, kTimerInitSync);
        KillTimer(m_glassBgHwnd, kTimerBarTick);
        KillTimer(m_glassBgHwnd, kTimerIslandAnim);
        KillTimer(m_glassBgHwnd, kTimerDuoAnim);
        KillTimer(m_glassBgHwnd, kTimerDuoAutoCollapse);
        KillTimer(m_glassBgHwnd, kTimerDuoHoverGuard);
        KillTimer(m_glassBgHwnd, kTimerTrayOverflowCleanup);
        KillTimer(m_glassBgHwnd, kTimerPreviewShow);
        KillTimer(m_glassBgHwnd, kTimerPreviewHide);
        KillTimer(m_glassBgHwnd, kTimerPreviewGuard);
        KillTimer(m_glassBgHwnd, kTimerPeekShow);
        KillTimer(m_glassBgHwnd, kTimerAsyncBarRefresh);
        KillTimer(m_glassBgHwnd, kTimerPwaIconRecheck);
    }
    if (m_duoHitHwnd) {
        DestroyWindow(m_duoHitHwnd);
        m_duoHitHwnd = nullptr;
    }
    m_barHitDcompTarget.Reset();
    if (m_barHitHwnd) {
        DestroyWindow(m_barHitHwnd);
        m_barHitHwnd = nullptr;
    }
    DestroyPreviewResources();
    m_lastBarHitX = m_lastBarHitY = m_lastBarHitW = m_lastBarHitH = 0;
    m_lastLeftPillPx = {};
    m_lastDuoPillPx = {};
    m_lastClockPillPx = {};
    m_lastDuoHitX = 0;
    m_lastDuoHitY = 0;
    m_lastDuoHitW = 0;
    m_lastDuoHitH = 0;
    ReleaseRenderResources();
    if (m_glassBgHwnd) {
        DestroyWindow(m_glassBgHwnd);
        m_glassBgHwnd = nullptr;
    }
    m_bgW = 0;
    m_bgH = 0;
}

bool StatusBarModule::CreateRenderResources() {
    ReleaseRenderResources();
    if (!m_ctx || !m_glassBgHwnd || m_bgW <= 0 || m_bgH <= 0) {
        return false;
    }
    auto& g = m_ctx->Graphics();
    if (!g.CreateD2DDeviceContext(m_d2dContext) ||
        !g.CreateSwapChainForComposition(static_cast<UINT>(m_bgW), static_cast<UINT>(m_bgH), m_swapChain) ||
        !BindBackBuffer()) {
        return false;
    }
    IDCompositionDesktopDevice* dcomp = g.DCompDevice();
    if (!dcomp ||
        FAILED(dcomp->CreateTargetForHwnd(m_glassBgHwnd, TRUE, &m_dcompTarget)) ||
        FAILED(dcomp->CreateVisual(&m_dcompVisual)) ||
        FAILED(m_dcompVisual->SetContent(m_swapChain.Get())) ||
        FAILED(m_dcompTarget->SetRoot(m_dcompVisual.Get())) ||
        FAILED(dcomp->Commit())) {
        return false;
    }
    return true;
}

void StatusBarModule::RequestLensRedraw() {
    m_barDirty = true;
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

bool StatusBarModule::EnsureLensTargets(UINT widthPx, UINT heightPx) {
    if (!m_ctx || !m_d2dContext || widthPx == 0 || heightPx == 0) {
        return false;
    }
    if (m_baseBarTex && m_blurredBackdropTex && m_lensTargetW == widthPx && m_lensTargetH == heightPx) {
        return true;
    }
    ReleaseLensTargets();
    ID3D11Device* dev = m_ctx->Graphics().D3DDevice();
    if (!dev) {
        return false;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = widthPx;
    td.Height = heightPx;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    const float dpi = 96.0f * m_dpiScale;
    D2D1_BITMAP_PROPERTIES1 targetProps = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi, dpi);
    D2D1_BITMAP_PROPERTIES1 sampleProps = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi, dpi);

    Microsoft::WRL::ComPtr<IDXGISurface> baseSurf, blurSurf;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &m_baseBarTex)) ||
        FAILED(dev->CreateShaderResourceView(m_baseBarTex.Get(), nullptr, &m_baseBarSRV)) ||
        FAILED(m_baseBarTex.As(&baseSurf)) ||
        FAILED(m_d2dContext->CreateBitmapFromDxgiSurface(baseSurf.Get(), &targetProps, &m_baseBarD2dBmp))) {
        ReleaseLensTargets();
        return false;
    }
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &m_blurredBackdropTex)) ||
        FAILED(dev->CreateRenderTargetView(m_blurredBackdropTex.Get(), nullptr, &m_blurredBackdropRTV)) ||
        FAILED(m_blurredBackdropTex.As(&blurSurf)) ||
        FAILED(m_d2dContext->CreateBitmapFromDxgiSurface(blurSurf.Get(), &sampleProps, &m_blurredBackdropD2dBmp))) {
        ReleaseLensTargets();
        return false;
    }

    m_lensTargetW = widthPx;
    m_lensTargetH = heightPx;
    return true;
}

void StatusBarModule::ReleaseLensTargets() {
    if (m_d2dContext) {
        m_d2dContext->SetTarget(nullptr);
    }
    m_blurredBackdropD2dBmp.Reset();
    m_blurredBackdropRTV.Reset();
    m_blurredBackdropTex.Reset();
    m_baseBarD2dBmp.Reset();
    m_baseBarSRV.Reset();
    m_baseBarTex.Reset();
    m_lensTargetW = 0;
    m_lensTargetH = 0;
}

void StatusBarModule::ReleaseRenderResources() {
    m_backdropCapture.Shutdown();
    m_lensEffect.Shutdown();
    ReleaseLensTargets();
    if (m_d2dContext) {
        m_d2dContext->SetTarget(nullptr);
    }
    m_swapChainRTV.Reset();
    m_targetBitmap.Reset();
    m_dcompVisual.Reset();
    m_dcompTarget.Reset();
    m_swapChain.Reset();
    m_d2dContext.Reset();
}

bool StatusBarModule::BindBackBuffer() {
    if (!m_swapChain || !m_d2dContext || !m_ctx) {
        return false;
    }
    m_d2dContext->SetTarget(nullptr);
    m_targetBitmap.Reset();
    m_swapChainRTV.Reset();
    Microsoft::WRL::ComPtr<IDXGISurface> surface;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> backBufTex;
    if (FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&surface))) ||
        FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBufTex)))) {
        return false;
    }
    if (ID3D11Device* dev = m_ctx->Graphics().D3DDevice()) {
        dev->CreateRenderTargetView(backBufTex.Get(), nullptr, &m_swapChainRTV);
        if (!m_lensEffect.IsActive() && m_lensTargetW == 0) {
            m_lensEffect.Initialize(dev);
        }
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

void StatusBarModule::UpdateBarMode() {
    const bool want = m_ctx && m_ctx->ConfigMgr().Config().hideSystemTaskbar;
    if (want == m_barMode) {
        return;
    }
    m_barMode = want;
    m_hoverItem = -1;
    if (m_glassBgHwnd) {
        // 自绘模式下玻璃层就是任务栏本体，必须在最上层并且接收鼠标；
        // 非自绘模式立刻退回"贴在任务栏下方、纯背景"的姿态，绝不挡原生点击。
        SetWindowPos(
            m_glassBgHwnd,
            m_barMode ? HWND_TOPMOST : HWND_BOTTOM,
            0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        if (!m_barMode) {
            HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
            if (tray) {
                SetWindowPos(m_glassBgHwnd, tray, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
        }
    }
    if (m_barMode) {
        RegisterAppBar();
        if (m_firstFrameReady) {
            TriggerAsyncBarRefresh();
        }
        SyncBarHitWindow(true);
        if (m_barHitHwnd && m_glassBgHwnd) {
            SetWindowPos(m_barHitHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            SetWindowPos(m_glassBgHwnd, m_barHitHwnd, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            if (m_duoHitHwnd && IsWindowVisible(m_duoHitHwnd)) {
                SetWindowPos(m_duoHitHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
            ClickAuditLog::Instance().LogWindowState("StatusBarRenderHwnd", m_glassBgHwnd);
            ClickAuditLog::Instance().LogWindowState("StatusBarHitHwnd", m_barHitHwnd);
        }
    } else {
        if (m_barHitHwnd) {
            ShowWindow(m_barHitHwnd, SW_HIDE);
        }
        UnregisterAppBar();
        m_barItems.clear();
    }
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

namespace {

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
    std::thread([notifyHwnd]() {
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
    }).detach();
}

void AppendUserPinnedTaskbar(std::vector<DockAppItem>& out, HWND notifyHwnd) {
    if (g_pinnedCacheState.load(std::memory_order_acquire) == 2) {
        std::lock_guard<std::mutex> lk(g_pinnedCacheMutex);
        out = g_pinnedCache;
        return;
    }
    TriggerAsyncPinnedTaskbarScan(notifyHwnd);
}

} // namespace
void StatusBarModule::RefreshDpiScale() {
    // 独立计算真实 DPI，不依赖 ApplySingleTaskbar 的执行路径。
    // 之前把计算放在那个函数里，结果被 hideSystemTaskbar 的提前 return 挡掉，
    // m_dpiScale 永远是默认 1.0，整套 DIP 换算全部失效。
    UINT dpiRaw = 0;

    if (m_glassBgHwnd) {
        dpiRaw = GetDpiForWindow(m_glassBgHwnd);
    }
    if (dpiRaw <= 96) {
        HWND anchor = m_glassBgHwnd ? m_glassBgHwnd : GetForegroundWindow();
        HMONITOR mon = MonitorFromWindow(anchor, MONITOR_DEFAULTTONEAREST);
        UINT dpiX = 0;
        UINT dpiY = 0;
        if (SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) && dpiX > 0) {
            dpiRaw = dpiX;
        }
    }
    if (dpiRaw <= 96) {
        dpiRaw = GetDpiForSystem();
    }
    if (dpiRaw == 0) {
        dpiRaw = 96;
    }
    m_dpiScale = static_cast<float>(dpiRaw) / 96.0f;
    m_realDpiRaw = dpiRaw;
}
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
    if (!m_asyncBarRefreshInFlight.compare_exchange_strong(expected, true)) {
        return;
    }
    HWND targetHwnd = m_glassBgHwnd;
    std::thread([this, targetHwnd]() {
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
        m_asyncBarRefreshInFlight.store(false, std::memory_order_release);
        if (!targetHwnd || !IsWindow(targetHwnd) ||
            !PostMessageW(targetHwnd, kMsgBarSnapshotReady, 0, reinterpret_cast<LPARAM>(st))) {
            for (auto& [k, grp] : st->groups) {
                if (grp.pwaIconCopy) DestroyIcon(grp.pwaIconCopy);
            }
            delete st;
        }
    }).detach();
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

void StatusBarModule::DrawBarClock(float dipW, float dipH, float padDip) {
    (void)dipW;
    (void)dipH;
    (void)padDip;
    using Microsoft::WRL::ComPtr;
    if (!m_d2dContext || !m_ctx) {
        return;
    }

    // 时间：13px SemiBold，等宽数字；日期：10px，白 70%
    if (!m_barClockFormat) {
        HRESULT hr = m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
            L"Segoe UI", nullptr,
            DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            14.0f, L"zh-CN", &m_barClockFormat);
        if (FAILED(hr)) {
            m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
                L"Microsoft YaHei UI", nullptr,
                DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                14.0f, L"zh-CN", &m_barClockFormat);
        }
        if (m_barClockFormat) {
            m_barClockFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);   // 时钟岛内严格居中
            m_barClockFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            // Segoe UI 数字天然等宽，跳秒时不会左右抖
        }
    }
    if (!m_barDateFormat) {
        HRESULT hr = m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
            L"Segoe UI", nullptr,
            DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            11.0f, L"zh-CN", &m_barDateFormat);
        if (FAILED(hr)) {
            m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
                L"Microsoft YaHei UI", nullptr,
                DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                11.0f, L"zh-CN", &m_barDateFormat);
        }
        if (m_barDateFormat) {
            m_barDateFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_barDateFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    if (!m_barClockFormat) {
        return;
    }

    SYSTEMTIME lt{};
    GetLocalTime(&lt);
    wchar_t clock[32]{};
    swprintf_s(clock, L"%02d:%02d", lt.wHour, lt.wMinute);
    wchar_t dateStr[32]{};
    swprintf_s(dateStr, L"%d/%d/%d", lt.wYear, lt.wMonth, lt.wDay);

    const float midY = (m_rightPillLocal.top + m_rightPillLocal.bottom) * 0.5f;

    // 行距 2px：时间在上、日期在下，整体在胶囊里居中
    const float timeH = 17.0f;
    const float dateH = 13.0f;
    const float totalH = timeH + 2.0f + dateH;
    const float top = midY - totalH * 0.5f;

    const D2D1_RECT_F boxTime = D2D1::RectF(m_clockPillLocal.left, top, m_clockPillLocal.right, top + timeH);
    const D2D1_RECT_F boxDate = D2D1::RectF(m_clockPillLocal.left, top + timeH + 2.0f, m_clockPillLocal.right, top + totalH);

    const ThemePalette pal = m_ctx->CurrentThemePalette();

    // 仅在深色/透明主题下垫轻微暗影；浅色磨砂主题保持干净锐利
    if (!pal.isLight) {
        ComPtr<ID2D1SolidColorBrush> shadow;
        if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(
                D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.45f), &shadow))) {
            const D2D1_RECT_F shR1 = D2D1::RectF(boxTime.left, boxTime.top + 1.0f,
                                                 boxTime.right, boxTime.bottom + 1.0f);
            m_d2dContext->DrawTextW(clock, static_cast<UINT32>(wcslen(clock)),
                                    m_barClockFormat.Get(), shR1, shadow.Get());
            if (m_barDateFormat) {
                const D2D1_RECT_F shR2 = D2D1::RectF(boxDate.left, boxDate.top + 1.0f,
                                                     boxDate.right, boxDate.bottom + 1.0f);
                m_d2dContext->DrawTextW(dateStr, static_cast<UINT32>(wcslen(dateStr)),
                                        m_barDateFormat.Get(), shR2, shadow.Get());
            }
        }
    }

    ComPtr<ID2D1SolidColorBrush> priBr;
    if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(pal.textPrimary, &priBr))) {
        m_d2dContext->DrawTextW(clock, static_cast<UINT32>(wcslen(clock)),
                                m_barClockFormat.Get(), boxTime, priBr.Get());
    }
    ComPtr<ID2D1SolidColorBrush> secBr;
    if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(pal.textSecondary, &secBr))) {
        if (m_barDateFormat) {
            m_d2dContext->DrawTextW(dateStr, static_cast<UINT32>(wcslen(dateStr)),
                                    m_barDateFormat.Get(), boxDate, secBr.Get());
        }
    }
}

void StatusBarModule::SampleSystemMetrics() {
    const ULONGLONG now = GetTickCount64();
    if (m_lastMetricSampleMs != 0 && (now - m_lastMetricSampleMs) < 1000) {
        return;
    }
    m_lastMetricSampleMs = now;

    FILETIME idleFt{}, kernelFt{}, userFt{};
    if (GetSystemTimes(&idleFt, &kernelFt, &userFt)) {
        auto toU64 = [](const FILETIME& ft) -> ULONGLONG {
            return (static_cast<ULONGLONG>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        };
        const ULONGLONG idle = toU64(idleFt);
        const ULONGLONG kernel = toU64(kernelFt);
        const ULONGLONG user = toU64(userFt);
        if (m_prevKernelTime != 0 || m_prevUserTime != 0) {
            const ULONGLONG dIdle = (idle >= m_prevIdleTime) ? (idle - m_prevIdleTime) : 0;
            const ULONGLONG dTotal = (kernel - m_prevKernelTime) + (user - m_prevUserTime);
            if (dTotal > 0) {
                const int pct = static_cast<int>(((dTotal - std::min(dIdle, dTotal)) * 100ULL) / dTotal);
                m_cpuPercent = std::clamp(pct, 0, 99);
            }
        }
        m_prevIdleTime = idle;
        m_prevKernelTime = kernel;
        m_prevUserTime = user;
    }

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        m_ramPercent = std::clamp(static_cast<int>(ms.dwMemoryLoad), 0, 99);
    }
}

void StatusBarModule::DrawUnifiedSegments() {
    if (!m_d2dContext || !m_ctx) {
        return;
    }
    using Microsoft::WRL::ComPtr;
    SampleSystemMetrics();

    const ThemePalette pal = m_ctx->CurrentThemePalette();

    if (!m_unifiedSmallFmt && m_ctx->Graphics().DWriteFactory()) {
        m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            11.5f, L"zh-CN", &m_unifiedSmallFmt);
        if (m_unifiedSmallFmt) {
            m_unifiedSmallFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            m_unifiedSmallFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{};
            trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
            ComPtr<IDWriteInlineObject> ell;
            if (SUCCEEDED(m_ctx->Graphics().DWriteFactory()->CreateEllipsisTrimmingSign(m_unifiedSmallFmt.Get(), &ell))) {
                m_unifiedSmallFmt->SetTrimming(&trim, ell.Get());
            }
        }
    }
    if (!m_unifiedSubFmt && m_ctx->Graphics().DWriteFactory()) {
        m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            10.0f, L"zh-CN", &m_unifiedSubFmt);
        if (m_unifiedSubFmt) {
            m_unifiedSubFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            m_unifiedSubFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{};
            trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
            ComPtr<IDWriteInlineObject> ell;
            if (SUCCEEDED(m_ctx->Graphics().DWriteFactory()->CreateEllipsisTrimmingSign(m_unifiedSubFmt.Get(), &ell))) {
                m_unifiedSubFmt->SetTrimming(&trim, ell.Get());
            }
        }
    }

    ComPtr<ID2D1SolidColorBrush> priBr, secBr, pillBg, pillStroke, hovBr, accentBr;
    m_d2dContext->CreateSolidColorBrush(pal.textPrimary, &priBr);
    m_d2dContext->CreateSolidColorBrush(pal.textSecondary, &secBr);
    m_d2dContext->CreateSolidColorBrush(pal.subPillFill, &pillBg);
    m_d2dContext->CreateSolidColorBrush(pal.subPillStroke, &pillStroke);
    m_d2dContext->CreateSolidColorBrush(pal.hoverFill, &hovBr);
    m_d2dContext->CreateSolidColorBrush(pal.accent, &accentBr);

    // 1. 内嵌 Search or open 搜索胶囊
    if (m_searchPillLocal.right > m_searchPillLocal.left + 20.0f) {
        const float r = (m_searchPillLocal.bottom - m_searchPillLocal.top) * 0.5f;
        const D2D1_ROUNDED_RECT sr = D2D1::RoundedRect(m_searchPillLocal, r, r);
        if (m_unifiedHoverZone == 1 && hovBr) {
            m_d2dContext->FillRoundedRectangle(sr, hovBr.Get());
        } else if (pillBg) {
            m_d2dContext->FillRoundedRectangle(sr, pillBg.Get());
        }
        if (pillStroke) {
            m_d2dContext->DrawRoundedRectangle(sr, pillStroke.Get(), 0.85f);
        }
        if (secBr) {
            const float gx = m_searchPillLocal.left + 15.0f;
            const float gy = (m_searchPillLocal.top + m_searchPillLocal.bottom) * 0.5f - 0.5f;
            m_d2dContext->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(gx, gy), 4.5f, 4.5f), secBr.Get(), 1.35f);
            m_d2dContext->DrawLine(D2D1::Point2F(gx + 3.2f, gy + 3.2f), D2D1::Point2F(gx + 6.2f, gy + 6.2f), secBr.Get(), 1.45f);
            if (m_unifiedSmallFmt) {
                const wchar_t* hint = L"Search or open";
                m_d2dContext->DrawTextW(
                    hint, static_cast<UINT32>(wcslen(hint)), m_unifiedSmallFmt.Get(),
                    D2D1::RectF(m_searchPillLocal.left + 28.0f, m_searchPillLocal.top, m_searchPillLocal.right - 10.0f, m_searchPillLocal.bottom),
                    secBr.Get());
            }
        }
    }

    // 2. 内嵌实时 SMTC 媒体胶囊
    if (m_mediaPillLocal.right > m_mediaPillLocal.left + 40.0f) {
        const MediaState& ms = m_ctx->Media().State();
        const float r = (m_mediaPillLocal.bottom - m_mediaPillLocal.top) * 0.5f;
        const D2D1_ROUNDED_RECT mr = D2D1::RoundedRect(m_mediaPillLocal, r, r);
        if (pillBg) {
            m_d2dContext->FillRoundedRectangle(mr, pillBg.Get());
        }
        if (pillStroke) {
            m_d2dContext->DrawRoundedRectangle(mr, pillStroke.Get(), 0.85f);
        }

        const float artSz = 24.0f;
        const float artX = m_mediaPillLocal.left + 7.0f;
        const float artY = (m_mediaPillLocal.top + m_mediaPillLocal.bottom - artSz) * 0.5f;
        const D2D1_RECT_F artR = D2D1::RectF(artX, artY, artX + artSz, artY + artSz);
        if (ms.hasSession && ms.coverBitmap) {
            ComPtr<ID2D1RoundedRectangleGeometry> cg;
            ComPtr<ID2D1Layer> cl;
            if (SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreateRoundedRectangleGeometry(D2D1::RoundedRect(artR, 6.0f, 6.0f), &cg)) &&
                SUCCEEDED(m_d2dContext->CreateLayer(&cl))) {
                m_d2dContext->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), cg.Get()), cl.Get());
                m_d2dContext->DrawBitmap(ms.coverBitmap, artR, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                m_d2dContext->PopLayer();
            }
        } else if (accentBr) {
            ComPtr<ID2D1SolidColorBrush> artBg;
            m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(pal.accent.r, pal.accent.g, pal.accent.b, 0.22f), &artBg);
            if (artBg) {
                m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(artR, 6.0f, 6.0f), artBg.Get());
            }
            if (m_unifiedSmallFmt) {
                m_unifiedSmallFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                m_d2dContext->DrawTextW(L"\x266B", 1, m_unifiedSmallFmt.Get(), artR, accentBr.Get());
                m_unifiedSmallFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            }
        }

        const float textL = artR.right + 7.0f;
        const float textR = m_mediaPrevLocal.left - 4.0f;
        if (textR > textL + 16.0f) {
            const float midY = (m_mediaPillLocal.top + m_mediaPillLocal.bottom) * 0.5f;
            const std::wstring title = ms.hasSession && !ms.title.empty() ? ms.title : L"媒体控制";
            const std::wstring artist = ms.hasSession && !ms.artist.empty() ? ms.artist : (ms.isPlaying ? L"正在播放" : L"待机");
            if (m_unifiedSmallFmt && priBr) {
                m_d2dContext->DrawTextW(title.c_str(), static_cast<UINT32>(title.size()), m_unifiedSmallFmt.Get(),
                                        D2D1::RectF(textL, midY - 13.0f, textR, midY + 1.0f), priBr.Get());
            }
            if (m_unifiedSubFmt && secBr) {
                m_d2dContext->DrawTextW(artist.c_str(), static_cast<UINT32>(artist.size()), m_unifiedSubFmt.Get(),
                                        D2D1::RectF(textL, midY, textR, midY + 13.0f), secBr.Get());
            }
        }

        auto drawMediaBtn = [&](const D2D1_RECT_F& rBtn, int zone, bool isPlayBtn) {
            const float cx = (rBtn.left + rBtn.right) * 0.5f;
            const float cy = (rBtn.top + rBtn.bottom) * 0.5f;
            if (isPlayBtn && accentBr) {
                const float rad = (m_unifiedHoverZone == zone) ? 11.5f : 10.5f;
                m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), accentBr.Get());
                ComPtr<ID2D1SolidColorBrush> onAcc;
                m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f), &onAcc);
                if (onAcc) {
                    if (ms.isPlaying) {
                        m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 3.6f, cy - 4.2f, cx - 1.2f, cy + 4.2f), 1.0f, 1.0f), onAcc.Get());
                        m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + 1.2f, cy - 4.2f, cx + 3.6f, cy + 4.2f), 1.0f, 1.0f), onAcc.Get());
                    } else {
                        ComPtr<ID2D1PathGeometry> tri;
                        ComPtr<ID2D1GeometrySink> sink;
                        if (SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreatePathGeometry(&tri)) && SUCCEEDED(tri->Open(&sink))) {
                            sink->BeginFigure(D2D1::Point2F(cx - 2.8f, cy - 4.5f), D2D1_FIGURE_BEGIN_FILLED);
                            sink->AddLine(D2D1::Point2F(cx + 4.5f, cy));
                            sink->AddLine(D2D1::Point2F(cx - 2.8f, cy + 4.5f));
                            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                            sink->Close();
                            m_d2dContext->FillGeometry(tri.Get(), onAcc.Get());
                        }
                    }
                }
            } else {
                if (m_unifiedHoverZone == zone && hovBr) {
                    m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 9.5f, 9.5f), hovBr.Get());
                }
                if (priBr) {
                    const bool isPrev = (zone == 2);
                    const float dir = isPrev ? -1.0f : 1.0f;
                    m_d2dContext->DrawLine(D2D1::Point2F(cx + dir * 3.2f, cy - 3.5f), D2D1::Point2F(cx + dir * 3.2f, cy + 3.5f), priBr.Get(), 1.3f);
                    m_d2dContext->DrawLine(D2D1::Point2F(cx - dir * 3.0f, cy - 3.2f), D2D1::Point2F(cx + dir * 1.8f, cy), priBr.Get(), 1.3f);
                    m_d2dContext->DrawLine(D2D1::Point2F(cx - dir * 3.0f, cy + 3.2f), D2D1::Point2F(cx + dir * 1.8f, cy), priBr.Get(), 1.3f);
                }
            }
        };
        drawMediaBtn(m_mediaPrevLocal, 2, false);
        drawMediaBtn(m_mediaPlayLocal, 3, true);
        drawMediaBtn(m_mediaNextLocal, 4, false);
    }
}

// ===== Duo 中岛：点击展开 / 收起，8ms 定时器驱动物理弹簧 =====
bool StatusBarModule::PointInDuoIsland(float xDip, float yDip) const {
    return xDip >= m_duoPillLocal.left && xDip <= m_duoPillLocal.right
        && yDip >= m_duoPillLocal.top  && yDip <= m_duoPillLocal.bottom;
}

bool StatusBarModule::InvokeTrayOverflowViaUia(bool& outOpenedNative) {
    outOpenedNative = false;
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!tray) {
        return false;
    }
    Microsoft::WRL::ComPtr<IUIAutomation> uia;
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia))) || !uia) {
        return false;
    }
    Microsoft::WRL::ComPtr<IUIAutomationElement> root;
    if (FAILED(uia->ElementFromHandle(tray, &root)) || !root) {
        return false;
    }
    VARIANT vBtn{};
    vBtn.vt = VT_I4;
    vBtn.lVal = UIA_ButtonControlTypeId;
    Microsoft::WRL::ComPtr<IUIAutomationCondition> btnCond;
    if (FAILED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vBtn, &btnCond)) || !btnCond) {
        return false;
    }
    Microsoft::WRL::ComPtr<IUIAutomationElementArray> all;
    if (FAILED(root->FindAll(TreeScope_Descendants, btnCond.Get(), &all)) || !all) {
        return false;
    }

    int count = 0;
    all->get_Length(&count);
    Microsoft::WRL::ComPtr<IUIAutomationElement> chevronEl;
    for (int i = 0; i < count; ++i) {
        Microsoft::WRL::ComPtr<IUIAutomationElement> el;
        if (FAILED(all->GetElement(i, &el)) || !el) {
            continue;
        }
        BSTR nameBstr = nullptr;
        BSTR aidBstr = nullptr;
        BSTR clsBstr = nullptr;
        el->get_CurrentName(&nameBstr);
        el->get_CurrentAutomationId(&aidBstr);
        el->get_CurrentClassName(&clsBstr);
        const std::wstring name = nameBstr ? nameBstr : L"";
        const std::wstring aid = aidBstr ? aidBstr : L"";
        const std::wstring cls = clsBstr ? clsBstr : L"";
        if (nameBstr) SysFreeString(nameBstr);
        if (aidBstr) SysFreeString(aidBstr);
        if (clsBstr) SysFreeString(clsBstr);

        const bool isChevron =
            cls.find(L"Chevron") != std::wstring::npos ||
            aid.find(L"Chevron") != std::wstring::npos ||
            aid == L"1502" ||
            name.find(L"显示隐藏的图标") != std::wstring::npos ||
            name.find(L"Show hidden icons") != std::wstring::npos ||
            name.find(L"通知雪佛龙") != std::wstring::npos;
        if (isChevron) {
            chevronEl = el;
            break;
        }
    }
    if (!chevronEl) {
        return false;
    }

    Microsoft::WRL::ComPtr<IUIAutomationInvokePattern> inv;
    if (SUCCEEDED(chevronEl->GetCurrentPatternAs(UIA_InvokePatternId, IID_PPV_ARGS(&inv))) && inv) {
        if (SUCCEEDED(inv->Invoke())) {
            HWND ov = FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr);
            if (!ov) {
                ov = FindWindowW(L"NotifyIconOverflowWindow", nullptr);
            }
            if (ov && IsWindowVisible(ov)) {
                RECT ovRc{};
                if (GetWindowRect(ov, &ovRc)) {
                    const int ovW = std::max<int>(1, ovRc.right - ovRc.left);
                    const int ovH = std::max<int>(1, ovRc.bottom - ovRc.top);
                    const float duoW = m_duoPillLocal.right - m_duoPillLocal.left;
                    const float slotW = (duoW - 36.0f) / 6.0f;
                    const float chevronCxDip = m_duoPillLocal.left + 18.0f + slotW * 0.5f;
                    int tx = m_bgWinX + static_cast<int>(std::lround(chevronCxDip * m_dpiScale)) - ovW / 2;
                    int ty = m_bgWinY + static_cast<int>(std::lround((m_duoPillLocal.top - 12.0f) * m_dpiScale)) - ovH;
                    const int monL = m_monitorRect.left + static_cast<int>(std::lround(10.0f * m_dpiScale));
                    const int monR = m_monitorRect.right - static_cast<int>(std::lround(10.0f * m_dpiScale));
                    if (monR > monL + ovW) {
                        tx = std::clamp(tx, monL, monR - ovW);
                    }
                    ty = std::max<int>(m_monitorRect.top + 8, ty);
                    SetWindowPos(ov, HWND_TOPMOST, tx, ty, ovW, ovH, SWP_NOACTIVATE | SWP_SHOWWINDOW);
                }
                outOpenedNative = true;
            }
            return true;
        }
    }
    return false;
}

namespace {
StatusBarModule* g_activePopupHookOwner = nullptr;
HWND g_activePopupHwnd = nullptr;
HWND g_activePopupGlassHwnd = nullptr;
HWND g_fullscreenHookGlassHwnd = nullptr;
HWND g_fullscreenHookPreviewHwnd = nullptr;

bool IsNativeContextMenuOpen() {
    HWND hMenu = FindWindowW(L"#32768", nullptr);
    if (hMenu && IsWindowVisible(hMenu)) {
        return true;
    }
    HWND hXamlPop = FindWindowW(L"Xaml_WindowedPopupClass", nullptr);
    if (hXamlPop && IsWindowVisible(hXamlPop)) {
        return true;
    }
    return false;
}

bool IsSystemClutterTrayExe(const std::wstring& exeLower) {
    return exeLower == L"sndvol.exe" ||
           exeLower == L"sihost.exe" ||
           exeLower == L"shellexperiencehost.exe" ||
           exeLower == L"startmenuexperiencehost.exe" ||
           exeLower == L"searchhost.exe" ||
           exeLower == L"ctfmon.exe" ||
           exeLower == L"lockapp.exe" ||
           exeLower == L"textinputhost.exe" ||
           exeLower == L"liquidglass.exe" ||
           exeLower == L"vellum.exe";
}

bool IsSystemClutterTrayName(const std::wstring& name) {
    // 仅过滤已在右岛原生呈现的系统状态项（扬声器/网络/电量/输入法），保留 Windows 安全中心、蓝牙等真实托盘项
    static const wchar_t* kExactOrPrefix[] = {
        L"显示隐藏的图标", L"Show hidden icons",
        L"输入指示器", L"Input Indicator",
        L"通知中心", L"Notification Center",
        L"操作中心", L"Action Center",
        L"系统托盘", L"System tray"
    };
    for (const wchar_t* kw : kExactOrPrefix) {
        if (name.find(kw) != std::wstring::npos) {
            return true;
        }
    }
    static const wchar_t* kStartsWith[] = {
        L"扬声器", L"Speakers", L"Volume", L"静音",
        L"网络", L"Internet 访问", L"Network",
        L"电池状态", L"Battery status", L"可用电源"
    };
    for (const wchar_t* pf : kStartsWith) {
        if (name.rfind(pf, 0) == 0) {
            return true;
        }
    }
    return false;
}

void BroadcastTaskbarCreatedToAllWindows() {
    static std::atomic<ULONGLONG> s_lastBroadcastMs{ 0 };
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG prev = s_lastBroadcastMs.load(std::memory_order_acquire);
    if (prev != 0 && now - prev < 15000) {
        return;
    }
    s_lastBroadcastMs.store(now, std::memory_order_release);

    const UINT msgCreated = RegisterWindowMessageW(L"TaskbarCreated");
    if (msgCreated == 0) {
        return;
    }
    const DWORD selfPid = GetCurrentProcessId();
    DWORD explorerPid = 0;
    if (HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
        GetWindowThreadProcessId(tray, &explorerPid);
    }

    // 1. 广播给全部顶层窗口（含隐藏顶层窗口）
    SendNotifyMessageW(HWND_BROADCAST, msgCreated, 0, 0);
    struct EnumBroadcastCtx { UINT msg; DWORD selfPid; DWORD expPid; } bctx{ msgCreated, selfPid, explorerPid };
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<const EnumBroadcastCtx*>(lp);
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid != 0 && pid != c->selfPid && (c->expPid == 0 || pid != c->expPid)) {
            PostMessageW(h, c->msg, 0, 0);
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&bctx));

    // 2. 枚举全部 HWND_MESSAGE 消息窗口（Electron / Qt / Tauri / Rust / .NET 托盘常驻于此，HWND_BROADCAST 无法触达）
    HWND hMsg = nullptr;
    int guard = 0;
    while ((hMsg = FindWindowExW(HWND_MESSAGE, hMsg, nullptr, nullptr)) != nullptr && guard++ < 4096) {
        DWORD pid = 0;
        GetWindowThreadProcessId(hMsg, &pid);
        if (pid == 0 || pid == selfPid || (explorerPid != 0 && pid == explorerPid)) {
            continue;
        }
        PostMessageW(hMsg, msgCreated, 0, 0);
    }
}
} // namespace

LRESULT CALLBACK StatusBarModule::PopupOutsideMouseHookProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && g_activePopupHwnd && g_activePopupGlassHwnd &&
        (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN)) {
        // 若用户正在操作托盘应用弹出的原生右键菜单，绝不关闭托盘/收起中岛，等操作完后再关闭
        if (IsNativeContextMenuOpen()) {
            return CallNextHookEx(nullptr, nCode, wParam, lParam);
        }
        const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
        RECT pr{};
        if (GetWindowRect(g_activePopupHwnd, &pr)) {
            if (!PtInRect(&pr, ms->pt)) {
                PostMessageW(g_activePopupGlassHwnd, kMsgCloseDuoPopup, 0, 0);
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

LRESULT CALLBACK StatusBarModule::FullscreenWinKeyHookProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && g_fullscreenHookGlassHwnd &&
        (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        if (kb && (kb->vkCode == VK_LWIN || kb->vkCode == VK_RWIN)) {
            PostMessageW(g_fullscreenHookGlassHwnd, kMsgFullscreenWinSummon, 0, 0);
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

LRESULT CALLBACK StatusBarModule::FullscreenDismissMouseHookProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && g_fullscreenHookGlassHwnd &&
        (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN)) {
        const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
        RECT gr{};
        if (GetWindowRect(g_fullscreenHookGlassHwnd, &gr) && PtInRect(&gr, ms->pt)) {
            return CallNextHookEx(nullptr, nCode, wParam, lParam);
        }
        if (g_fullscreenHookPreviewHwnd && IsWindowVisible(g_fullscreenHookPreviewHwnd)) {
            RECT pvr{};
            if (GetWindowRect(g_fullscreenHookPreviewHwnd, &pvr) && PtInRect(&pvr, ms->pt)) {
                return CallNextHookEx(nullptr, nCode, wParam, lParam);
            }
        }
        if (g_activePopupHwnd && IsWindowVisible(g_activePopupHwnd)) {
            RECT dr{};
            if (GetWindowRect(g_activePopupHwnd, &dr) && PtInRect(&dr, ms->pt)) {
                return CallNextHookEx(nullptr, nCode, wParam, lParam);
            }
        }
        PostMessageW(g_fullscreenHookGlassHwnd, kMsgFullscreenWinDismiss, 0, 0);
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

void StatusBarModule::UpdateFullscreenHooks() {
    g_fullscreenHookGlassHwnd = m_glassBgHwnd;
    g_fullscreenHookPreviewHwnd = m_previewHwnd;
    // 仅在全屏隐藏期间挂载 Win 键唤出钩子；非全屏时彻底卸载（空闲 0 占用）
    if (m_fullscreenHidden && !m_fullscreenWinPinned && m_glassBgHwnd) {
        if (!m_fullscreenKeyHook) {
            m_fullscreenKeyHook = SetWindowsHookExW(WH_KEYBOARD_LL, &StatusBarModule::FullscreenWinKeyHookProc, nullptr, 0);
        }
    } else if (m_fullscreenKeyHook) {
        UnhookWindowsHookEx(m_fullscreenKeyHook);
        m_fullscreenKeyHook = nullptr;
    }
    // 仅在全屏按 Win 键固定显示期间挂载外部点击收起钩子
    if (m_fullscreenWinPinned && m_glassBgHwnd) {
        if (!m_fullscreenDismissMouseHook) {
            m_fullscreenDismissMouseHook = SetWindowsHookExW(WH_MOUSE_LL, &StatusBarModule::FullscreenDismissMouseHookProc, nullptr, 0);
        }
    } else if (m_fullscreenDismissMouseHook) {
        UnhookWindowsHookEx(m_fullscreenDismissMouseHook);
        m_fullscreenDismissMouseHook = nullptr;
    }
}

void StatusBarModule::EnumTrayItemsViaUia() {
    m_trayOverflowItems.clear();
    m_trayOverflowHover = -1;

    constexpr size_t kMaxTrayEntries = 40;
    std::unordered_set<uint64_t> seenSpyHwndUid;
    std::unordered_map<std::wstring, int> spyBudgetByName;
    std::unordered_map<std::wstring, int> spyBudgetByExe;
    std::unordered_set<std::wstring> seenUiaAids;

    // 1. 优先读取 TaskbarTap.dll 旁路 WM_COPYDATA(SHELLTRAYDATA) 捕获的真实后台应用
    //    按 (targetHwnd, uID) 精确去重，完整保留微信/QQ 等多开应用的所有托盘实例
    HANDLE hMap = OpenFileMappingW(FILE_MAP_READ, FALSE, kTraySpyMapName);
    if (hMap) {
        if (const auto* mem = static_cast<const TraySpySharedMem*>(
                MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, sizeof(TraySpySharedMem)))) {
            if (mem->magic == kTraySpyMagic) {
                const DWORD selfPid = GetCurrentProcessId();
                for (uint32_t i = 0; i < kTraySpyMaxItems && m_trayOverflowItems.size() < kMaxTrayEntries; ++i) {
                    const auto& rec = mem->items[i];
                    if (!rec.active) continue;
                    HWND targetHwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(rec.hwnd));
                    if (!targetHwnd || !IsWindow(targetHwnd)) continue;
                    DWORD pid = rec.pid;
                    if (pid == 0) GetWindowThreadProcessId(targetHwnd, &pid);
                    if (pid == selfPid) continue;

                    const uint64_t spyKey = (static_cast<uint64_t>(rec.hwnd) << 16) ^ static_cast<uint64_t>(rec.uID);
                    if (!seenSpyHwndUid.insert(spyKey).second) {
                        continue;
                    }

                    TrayOverflowEntry entry{};
                    entry.targetHwnd = targetHwnd;
                    entry.uID = rec.uID;
                    entry.uCallbackMessage = rec.uCallbackMessage;
                    entry.uVersion = rec.uVersion;
                    entry.pid = pid;
                    entry.fromSpy = true;
                    if (rec.hasIconPixels != 0) {
                        entry.hasBgra = true;
                        entry.iconBgra.assign(rec.iconBgra, rec.iconBgra + kTrayIconBytes);
                    }
                    if (rec.szTip[0] != L'\0') {
                        entry.name = rec.szTip;
                    }
                    std::wstring exeLower;
                    if (pid != 0) {
                        HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
                        if (hProc) {
                            wchar_t exeBuf[MAX_PATH]{};
                            DWORD sz = MAX_PATH;
                            if (QueryFullProcessImageNameW(hProc, 0, exeBuf, &sz)) {
                                entry.exePath = exeBuf;
                                exeLower = std::filesystem::path(exeBuf).filename().wstring();
                                std::transform(exeLower.begin(), exeLower.end(), exeLower.begin(), [](wchar_t c) {
                                    return static_cast<wchar_t>(std::towlower(c));
                                });
                                if (entry.name.empty()) {
                                    entry.name = std::filesystem::path(exeBuf).stem().wstring();
                                }
                            }
                            CloseHandle(hProc);
                        }
                    }
                    if (IsSystemClutterTrayExe(exeLower) || IsSystemClutterTrayName(entry.name)) {
                        continue;
                    }
                    // explorer.exe 自带托盘项仅保留蓝牙/硬件安全弹出等真实托盘，过滤空白/扬声器/网络
                    if (exeLower == L"explorer.exe") {
                        const bool keepExplorerItem = (entry.name.find(L"蓝牙") != std::wstring::npos ||
                                                       entry.name.find(L"Bluetooth") != std::wstring::npos ||
                                                       entry.name.find(L"安全删除") != std::wstring::npos);
                        if (!keepExplorerItem) {
                            continue;
                        }
                    }
                    if (entry.name.empty()) entry.name = L"后台应用";
                    std::wstring low = entry.name;
                    std::transform(low.begin(), low.end(), low.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
                    spyBudgetByName[low] += 1;
                    if (!exeLower.empty()) {
                        spyBudgetByExe[exeLower] += 1;
                    }
                    m_trayOverflowItems.push_back(std::move(entry));
                }
            }
            UnmapViewOfFile(mem);
        }
        CloseHandle(hMap);
    }

    // 2. 存量托盘软件补齐：扫描全部 3 个托盘根窗，使用配额抵扣避免与 Spy 重复，同时完整保留多开实例
    Microsoft::WRL::ComPtr<IUIAutomation> uia;
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia))) || !uia) {
        return;
    }
    const HWND roots[3] = {
        FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr),
        FindWindowW(L"NotifyIconOverflowWindow", nullptr),
        FindWindowW(L"Shell_TrayWnd", nullptr)
    };
    VARIANT vBtn{};
    vBtn.vt = VT_I4;
    vBtn.lVal = UIA_ButtonControlTypeId;
    Microsoft::WRL::ComPtr<IUIAutomationCondition> btnCond;
    if (FAILED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vBtn, &btnCond)) || !btnCond) {
        return;
    }
    for (HWND rHwnd : roots) {
        if (!rHwnd) {
            continue;
        }
        Microsoft::WRL::ComPtr<IUIAutomationElement> root;
        if (FAILED(uia->ElementFromHandle(rHwnd, &root)) || !root) {
            continue;
        }
        Microsoft::WRL::ComPtr<IUIAutomationElementArray> arr;
        if (FAILED(root->FindAll(TreeScope_Descendants, btnCond.Get(), &arr)) || !arr) {
            continue;
        }
        int len = 0;
        arr->get_Length(&len);
        for (int i = 0; i < len && m_trayOverflowItems.size() < kMaxTrayEntries; ++i) {
            Microsoft::WRL::ComPtr<IUIAutomationElement> el;
            if (FAILED(arr->GetElement(i, &el)) || !el) {
                continue;
            }
            BSTR nameBstr = nullptr;
            BSTR aidBstr = nullptr;
            BSTR clsBstr = nullptr;
            el->get_CurrentName(&nameBstr);
            el->get_CurrentAutomationId(&aidBstr);
            el->get_CurrentClassName(&clsBstr);
            std::wstring name = nameBstr ? nameBstr : L"";
            std::wstring aid = aidBstr ? aidBstr : L"";
            std::wstring cls = clsBstr ? clsBstr : L"";
            if (nameBstr) SysFreeString(nameBstr);
            if (aidBstr) SysFreeString(aidBstr);
            if (clsBstr) SysFreeString(clsBstr);

            if (rHwnd == roots[2]) {
                const bool isNotify = cls.find(L"NotifyIcon") != std::wstring::npos ||
                                      aid.find(L"NotifyItem") != std::wstring::npos;
                if (!isNotify) {
                    continue;
                }
            }
            if (name.empty() || IsSystemClutterTrayName(name)) {
                continue;
            }
            // 同一个 UIA 按钮若在多个根窗中重复出现，按 AutomationId 去重（不同多开实例拥有不同 AutomationId）
            if (!aid.empty() && !seenUiaAids.insert(aid).second) {
                continue;
            }

            std::wstring low = name;
            std::transform(low.begin(), low.end(), low.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });

            TrayOverflowEntry entry{};
            entry.name = std::move(name);
            entry.automationId = std::move(aid);
            int elPid = 0;
            std::wstring exeLower;
            if (SUCCEEDED(el->get_CurrentProcessId(&elPid)) && elPid > 0) {
                entry.pid = static_cast<DWORD>(elPid);
                if (entry.pid == GetCurrentProcessId()) {
                    continue;
                }
                HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.pid);
                if (hProc) {
                    wchar_t exeBuf[MAX_PATH]{};
                    DWORD sz = MAX_PATH;
                    if (QueryFullProcessImageNameW(hProc, 0, exeBuf, &sz)) {
                        std::wstring candExe = std::filesystem::path(exeBuf).filename().wstring();
                        std::transform(candExe.begin(), candExe.end(), candExe.begin(), [](wchar_t c) {
                            return static_cast<wchar_t>(std::towlower(c));
                        });
                        // Win11 XAML 托盘按钮的 UIA 宿主进程经常是 explorer.exe，不应误判为系统垃圾
                        if (candExe != L"explorer.exe") {
                            entry.exePath = exeBuf;
                            exeLower = std::move(candExe);
                        }
                    }
                    CloseHandle(hProc);
                }
            }
            if (!exeLower.empty() && IsSystemClutterTrayExe(exeLower)) {
                continue;
            }
            // 与 Spy 阶段做配额抵扣：若 Spy 已捕获 N 个同名/同 exe 实例，则跳过前 N 个 UIA 对应项，保留第 N+1 个多开实例
            auto itName = spyBudgetByName.find(low);
            if (itName != spyBudgetByName.end() && itName->second > 0) {
                itName->second -= 1;
                continue;
            }
            if (!exeLower.empty()) {
                auto itExe = spyBudgetByExe.find(exeLower);
                if (itExe != spyBudgetByExe.end() && itExe->second > 0) {
                    itExe->second -= 1;
                    continue;
                }
            }
            m_trayOverflowItems.push_back(std::move(entry));
        }
    }

    // 2.5 兜底补齐早于 Vellum 启动且不响应 TaskbarCreated 的存量托盘应用（如雷电模拟器 dnplayer.exe 等）：
    //     结合 Win11 HKCU\Control Panel\NotifyIconSettings 与当前运行进程/托盘隐藏窗特征精确识别，不误报普通浏览器
    {
        struct PidWinInfo {
            bool hasTrayClassWindow = false;
            bool hasVisibleMainWindow = false;
            HWND bestMainHwnd = nullptr;
            std::wstring bestMainTitle;
        };
        std::unordered_map<DWORD, PidWinInfo> pidWins;
        EnumWindows([](HWND h, LPARAM lp) -> BOOL {
            auto* map = reinterpret_cast<std::unordered_map<DWORD, PidWinInfo>*>(lp);
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (pid == 0) return TRUE;
            wchar_t clsBuf[128]{};
            GetClassNameW(h, clsBuf, 128);
            std::wstring clsLow = clsBuf;
            std::transform(clsLow.begin(), clsLow.end(), clsLow.begin(), [](wchar_t c) {
                return static_cast<wchar_t>(std::towlower(c));
            });
            auto& info = (*map)[pid];
            if (clsLow.find(L"tray") != std::wstring::npos || clsLow.find(L"notifyicon") != std::wstring::npos) {
                info.hasTrayClassWindow = true;
            }
            if (IsWindowVisible(h) && GetWindow(h, GW_OWNER) == nullptr &&
                (GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) == 0 &&
                clsLow != L"windows.ui.core.corewindow") {
                wchar_t titleBuf[256]{};
                GetWindowTextW(h, titleBuf, 256);
                RECT rc{};
                if (GetWindowRect(h, &rc) && (rc.right - rc.left) > 80 && (rc.bottom - rc.top) > 60) {
                    info.hasVisibleMainWindow = true;
                    if (!info.bestMainHwnd || (info.bestMainTitle.empty() && titleBuf[0] != L'\0')) {
                        info.bestMainHwnd = h;
                        info.bestMainTitle = titleBuf;
                    }
                }
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&pidWins));

        // 枚举当前运行进程（exeLower -> {pid, fullPath}）
        struct RunningProcEntry { DWORD pid; std::wstring fullPath; };
        std::unordered_map<std::wstring, std::vector<RunningProcEntry>> runningByExeName;
        const DWORD selfPid = GetCurrentProcessId();
        HANDLE hSnap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (hSnap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            if (Process32FirstW(hSnap, &pe)) {
                do {
                    if (pe.th32ProcessID == 0 || pe.th32ProcessID == selfPid) continue;
                    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
                    if (!hProc) continue;
                    wchar_t exeBuf[MAX_PATH]{};
                    DWORD sz = MAX_PATH;
                    if (QueryFullProcessImageNameW(hProc, 0, exeBuf, &sz)) {
                        std::wstring exeName = std::filesystem::path(exeBuf).filename().wstring();
                        std::transform(exeName.begin(), exeName.end(), exeName.begin(), [](wchar_t c) {
                            return static_cast<wchar_t>(std::towlower(c));
                        });
                        runningByExeName[exeName].push_back({ pe.th32ProcessID, exeBuf });
                    }
                    CloseHandle(hProc);
                } while (Process32NextW(hSnap, &pe));
            }
            CloseHandle(hSnap);
        }

        // 记录已收集的 exe 名称与 PID，避免重复添加
        std::unordered_set<DWORD> existingPids;
        std::unordered_set<std::wstring> existingExes;
        for (const auto& it : m_trayOverflowItems) {
            if (it.pid != 0) existingPids.insert(it.pid);
            if (!it.exePath.empty()) {
                std::wstring fn = std::filesystem::path(it.exePath).filename().wstring();
                std::transform(fn.begin(), fn.end(), fn.begin(), [](wchar_t c) {
                    return static_cast<wchar_t>(std::towlower(c));
                });
                existingExes.insert(fn);
            }
        }

        HKEY hNotifyKey = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\NotifyIconSettings", 0, KEY_READ, &hNotifyKey) == ERROR_SUCCESS) {
            DWORD subCount = 0;
            RegQueryInfoKeyW(hNotifyKey, nullptr, nullptr, nullptr, &subCount, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
            std::unordered_set<std::wstring> checkedExeNames;
            for (DWORD si = 0; si < subCount && m_trayOverflowItems.size() < kMaxTrayEntries; ++si) {
                wchar_t subName[128]{};
                DWORD subLen = 128;
                if (RegEnumKeyExW(hNotifyKey, si, subName, &subLen, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
                    continue;
                }
                HKEY hSub = nullptr;
                if (RegOpenKeyExW(hNotifyKey, subName, 0, KEY_READ, &hSub) != ERROR_SUCCESS) {
                    continue;
                }
                wchar_t exePathBuf[512]{};
                DWORD exePathBytes = sizeof(exePathBuf);
                DWORD regType = 0;
                const bool hasExe = (RegQueryValueExW(hSub, L"ExecutablePath", nullptr, &regType,
                                                      reinterpret_cast<LPBYTE>(exePathBuf), &exePathBytes) == ERROR_SUCCESS &&
                                     (regType == REG_SZ || regType == REG_EXPAND_SZ));
                wchar_t tipBuf[256]{};
                DWORD tipBytes = sizeof(tipBuf);
                const bool hasTip = (RegQueryValueExW(hSub, L"InitialTooltip", nullptr, &regType,
                                                      reinterpret_cast<LPBYTE>(tipBuf), &tipBytes) == ERROR_SUCCESS &&
                                     (regType == REG_SZ || regType == REG_EXPAND_SZ) && tipBuf[0] != L'\0');
                RegCloseKey(hSub);
                if (!hasExe) continue;

                std::wstring regExeName = std::filesystem::path(exePathBuf).filename().wstring();
                std::transform(regExeName.begin(), regExeName.end(), regExeName.begin(), [](wchar_t c) {
                    return static_cast<wchar_t>(std::towlower(c));
                });
                if (regExeName.empty() || regExeName == L"explorer.exe" || regExeName == L"svchost.exe" ||
                    regExeName == L"rundll32.exe" || IsSystemClutterTrayExe(regExeName) ||
                    existingExes.count(regExeName) > 0 || !checkedExeNames.insert(regExeName).second) {
                    continue;
                }

                auto itRun = runningByExeName.find(regExeName);
                if (itRun == runningByExeName.end()) continue;

                const bool exeNameHasTray = (regExeName.find(L"tray") != std::wstring::npos);
                for (const auto& proc : itRun->second) {
                    if (m_trayOverflowItems.size() >= kMaxTrayEntries) break;
                    if (existingPids.count(proc.pid) > 0) continue;
                    const auto itWin = pidWins.find(proc.pid);
                    const bool hasTrayWin = (itWin != pidWins.end() && itWin->second.hasTrayClassWindow);
                    const bool hasVisMain = (itWin != pidWins.end() && itWin->second.hasVisibleMainWindow);
                    // 仅当进程有托盘特征窗、exe 名含 tray、或有托盘提示且无可见主窗时才补齐，杜绝普通浏览器误入
                    if (!hasTrayWin && !exeNameHasTray && !(hasTip && !hasVisMain)) {
                        continue;
                    }
                    TrayOverflowEntry entry{};
                    entry.pid = proc.pid;
                    entry.exePath = proc.fullPath;
                    entry.fromSpy = false;
                    if (itWin != pidWins.end() && itWin->second.bestMainHwnd) {
                        entry.targetHwnd = itWin->second.bestMainHwnd;
                    }
                    std::wstring baseName = hasTip ? std::wstring(tipBuf) : std::filesystem::path(proc.fullPath).stem().wstring();
                    if (itWin != pidWins.end() && !itWin->second.bestMainTitle.empty() &&
                        itWin->second.bestMainTitle != baseName) {
                        entry.name = baseName + L" · " + itWin->second.bestMainTitle;
                    } else {
                        entry.name = std::move(baseName);
                    }
                    if (IsSystemClutterTrayName(entry.name)) continue;
                    existingPids.insert(proc.pid);
                    m_trayOverflowItems.push_back(std::move(entry));
                    // 非多开托盘窗进程只添加 1 条代表项，避免多进程子进程刷屏
                    if (!hasTrayWin) break;
                }
            }
            RegCloseKey(hNotifyKey);
        }
    }

    // 3. 将同名/同程序的多开实例相邻归组（保持各应用首次出现顺序，杜绝微信 #1 与微信 #2 拆散穿插）
    if (m_trayOverflowItems.size() > 1) {
        std::vector<TrayOverflowEntry> grouped;
        grouped.reserve(m_trayOverflowItems.size());
        std::vector<bool> used(m_trayOverflowItems.size(), false);
        auto groupKeyOf = [](const TrayOverflowEntry& e) -> std::wstring {
            std::wstring k = !e.exePath.empty() ? e.exePath : e.name;
            std::transform(k.begin(), k.end(), k.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
            return k;
        };
        for (size_t i = 0; i < m_trayOverflowItems.size(); ++i) {
            if (used[i]) continue;
            const std::wstring gk = groupKeyOf(m_trayOverflowItems[i]);
            used[i] = true;
            grouped.push_back(std::move(m_trayOverflowItems[i]));
            for (size_t j = i + 1; j < m_trayOverflowItems.size(); ++j) {
                if (!used[j] && groupKeyOf(m_trayOverflowItems[j]) == gk) {
                    used[j] = true;
                    grouped.push_back(std::move(m_trayOverflowItems[j]));
                }
            }
        }
        m_trayOverflowItems = std::move(grouped);
    }

    // 始终将琉光（Vellum）自身置于自绘托盘首位：左键打开设置中心，右键弹出完整琉光托盘菜单
    if (m_ctx && m_ctx->HostHwnd()) {
        TrayOverflowEntry selfEntry{};
        selfEntry.name = L"琉光 Vellum";
        wchar_t selfPath[MAX_PATH]{};
        if (GetModuleFileNameW(nullptr, selfPath, MAX_PATH) > 0) {
            selfEntry.exePath = selfPath;
        }
        selfEntry.targetHwnd = m_ctx->HostHwnd();
        selfEntry.pid = GetCurrentProcessId();
        selfEntry.uCallbackMessage = TrayIcon::kTrayCallbackMsg;
        selfEntry.fromSpy = true;
        m_trayOverflowItems.insert(m_trayOverflowItems.begin(), std::move(selfEntry));
    }
}

void StatusBarModule::InvokeTrayItemByIndex(int index, UINT mouseMsg, POINT screenPt) {
    if (index < 0 || index >= static_cast<int>(m_trayOverflowItems.size())) {
        return;
    }
    const auto entry = m_trayOverflowItems[static_cast<size_t>(index)];

    // 琉光自身托盘项：左键直达设置中心，右键呼出完整琉光托盘右键菜单
    if (entry.pid == GetCurrentProcessId() && m_ctx && m_ctx->HostHwnd()) {
        HideDuoQuickPopup();
        if (mouseMsg == WM_RBUTTONUP) {
            PostMessageW(m_ctx->HostHwnd(), TrayIcon::kTrayCallbackMsg, 0, static_cast<LPARAM>(WM_RBUTTONUP));
        } else {
            m_ctx->ToggleSettings();
        }
        return;
    }
    // 右键呼出应用原生菜单时，绝对不关闭托盘或收起中岛，等用户操作完菜单后再由外部点击/再次点击关闭
    if (mouseMsg != WM_RBUTTONUP) {
        HideDuoQuickPopup();
    }

    // 1. 真实 WM_COPYDATA 捕获项：严格按 uVersion 派发原生按压/抬起/双击/右键菜单消息；若跨权限被拒则由 TaskbarTap.dll 在 explorer 内代发
    if (entry.fromSpy && entry.targetHwnd && IsWindow(entry.targetHwnd) && entry.uCallbackMessage != 0) {
        if (entry.pid != 0) {
            AllowSetForegroundWindow(entry.pid);
        } else {
            AllowSetForegroundWindow(ASFW_ANY);
        }
        // 始终使用当前真实物理鼠标屏幕坐标，避免高 DPI / 弹窗坐标系偏移导致右键菜单飞到左上角
        POINT cursorPt{};
        if (GetCursorPos(&cursorPt)) {
            screenPt = cursorPt;
        }
        bool postedOk = true;
        const WPARAM v4CoordWp = MAKEWPARAM(static_cast<WORD>(screenPt.x), static_cast<WORD>(screenPt.y));
        if (entry.uVersion >= NOTIFYICON_VERSION_4) {
            if (mouseMsg == WM_LBUTTONUP) {
                postedOk = PostMessageW(entry.targetHwnd, entry.uCallbackMessage, v4CoordWp, MAKELPARAM(WM_LBUTTONDOWN, entry.uID)) != FALSE;
                PostMessageW(entry.targetHwnd, entry.uCallbackMessage, v4CoordWp, MAKELPARAM(WM_LBUTTONUP, entry.uID));
                PostMessageW(entry.targetHwnd, entry.uCallbackMessage, v4CoordWp, MAKELPARAM(NIN_SELECT, entry.uID));
            } else if (mouseMsg == WM_LBUTTONDBLCLK) {
                postedOk = PostMessageW(entry.targetHwnd, entry.uCallbackMessage, v4CoordWp, MAKELPARAM(WM_LBUTTONDBLCLK, entry.uID)) != FALSE;
                PostMessageW(entry.targetHwnd, entry.uCallbackMessage, v4CoordWp, MAKELPARAM(NIN_SELECT, entry.uID));
            } else if (mouseMsg == WM_RBUTTONUP) {
                postedOk = PostMessageW(entry.targetHwnd, entry.uCallbackMessage, v4CoordWp, MAKELPARAM(WM_RBUTTONDOWN, entry.uID)) != FALSE;
                PostMessageW(entry.targetHwnd, entry.uCallbackMessage, v4CoordWp, MAKELPARAM(WM_RBUTTONUP, entry.uID));
                PostMessageW(entry.targetHwnd, entry.uCallbackMessage, v4CoordWp, MAKELPARAM(WM_CONTEXTMENU, entry.uID));
            }
        } else {
            const WPARAM wp = static_cast<WPARAM>(entry.uID);
            if (mouseMsg == WM_LBUTTONUP) {
                postedOk = PostMessageW(entry.targetHwnd, entry.uCallbackMessage, wp, static_cast<LPARAM>(WM_LBUTTONDOWN)) != FALSE;
                PostMessageW(entry.targetHwnd, entry.uCallbackMessage, wp, static_cast<LPARAM>(WM_LBUTTONUP));
            } else if (mouseMsg == WM_LBUTTONDBLCLK) {
                postedOk = PostMessageW(entry.targetHwnd, entry.uCallbackMessage, wp, static_cast<LPARAM>(WM_LBUTTONDBLCLK)) != FALSE;
            } else if (mouseMsg == WM_RBUTTONUP) {
                // 旧版协议仅发 WM_RBUTTONDOWN/UP（应用通过 GetCursorPos 定位）；
                // 同时补发携带真实坐标的 v4 WM_CONTEXTMENU，兼容早于本程序启动的 Telegram/Qt/Electron 应用
                postedOk = PostMessageW(entry.targetHwnd, entry.uCallbackMessage, wp, static_cast<LPARAM>(WM_RBUTTONDOWN)) != FALSE;
                PostMessageW(entry.targetHwnd, entry.uCallbackMessage, wp, static_cast<LPARAM>(WM_RBUTTONUP));
                PostMessageW(entry.targetHwnd, entry.uCallbackMessage, v4CoordWp, MAKELPARAM(WM_CONTEXTMENU, entry.uID));
            }
        }
        if (!postedOk) {
            HANDLE hMap = OpenFileMappingW(FILE_MAP_WRITE, FALSE, kTraySpyMapName);
            if (hMap) {
                if (auto* mem = static_cast<TraySpySharedMem*>(MapViewOfFile(hMap, FILE_MAP_WRITE, 0, 0, sizeof(TraySpySharedMem)))) {
                    if (mem->magic == kTraySpyMagic) {
                        mem->relay.targetHwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(entry.targetHwnd));
                        mem->relay.uID = entry.uID;
                        mem->relay.uCallbackMessage = entry.uCallbackMessage;
                        mem->relay.uVersion = entry.uVersion;
                        mem->relay.pid = entry.pid;
                        mem->relay.mouseMsg = mouseMsg;
                        mem->relay.screenX = screenPt.x;
                        mem->relay.screenY = screenPt.y;
                        if (HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
                            const UINT relayMsg = RegisterWindowMessageW(kTrayRelayMsgName);
                            if (relayMsg != 0) {
                                PostMessageW(tray, relayMsg, 0, 0);
                            }
                        }
                    }
                    UnmapViewOfFile(mem);
                }
                CloseHandle(hMap);
            }
        }
        return;
    }

    // 1.5 非 Spy 兜底补齐项且已关联主窗口（如雷电模拟器等不响应 TaskbarCreated 的应用）：直接唤醒/置顶其对应实例主窗口
    if (!entry.fromSpy && entry.targetHwnd && IsWindow(entry.targetHwnd)) {
        if (mouseMsg == WM_LBUTTONUP || mouseMsg == WM_LBUTTONDBLCLK || mouseMsg == WM_RBUTTONUP) {
            ActivateSingleWindow(entry.targetHwnd);
            return;
        }
    }

    const std::wstring targetName = entry.name;
    const DWORD targetPid = entry.pid;

    // 不唤醒/显示 Shell_TrayWnd（0 帧闪烁），直接通过 UIA Invoke 触发后台托盘项
    bool invoked = false;
    Microsoft::WRL::ComPtr<IUIAutomation> uia;
    if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia))) && uia) {
        const HWND roots[3] = {
            FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr),
            FindWindowW(L"NotifyIconOverflowWindow", nullptr),
            FindWindowW(L"Shell_TrayWnd", nullptr)
        };
        VARIANT vBtn{};
        vBtn.vt = VT_I4;
        vBtn.lVal = UIA_ButtonControlTypeId;
        Microsoft::WRL::ComPtr<IUIAutomationCondition> btnCond;
        if (SUCCEEDED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vBtn, &btnCond)) && btnCond) {
            for (HWND rHwnd : roots) {
                if (!rHwnd || invoked) {
                    continue;
                }
                Microsoft::WRL::ComPtr<IUIAutomationElement> root;
                Microsoft::WRL::ComPtr<IUIAutomationElementArray> arr;
                if (FAILED(uia->ElementFromHandle(rHwnd, &root)) || !root ||
                    FAILED(root->FindAll(TreeScope_Descendants, btnCond.Get(), &arr)) || !arr) {
                    continue;
                }
                int len = 0;
                arr->get_Length(&len);
                for (int i = 0; i < len; ++i) {
                    Microsoft::WRL::ComPtr<IUIAutomationElement> el;
                    if (FAILED(arr->GetElement(i, &el)) || !el) {
                        continue;
                    }
                    BSTR nameBstr = nullptr;
                    el->get_CurrentName(&nameBstr);
                    const bool match = (nameBstr && targetName == nameBstr);
                    if (nameBstr) SysFreeString(nameBstr);
                    if (!match) {
                        continue;
                    }
                    Microsoft::WRL::ComPtr<IUIAutomationInvokePattern> inv;
                    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_InvokePatternId, IID_PPV_ARGS(&inv))) && inv) {
                        if (SUCCEEDED(inv->Invoke())) {
                            invoked = true;
                        }
                        break;
                    }
                }
            }
        }
    }
    // 若该托盘项进程有主窗口且 UIA Invoke 未激活，将其窗口切到前台
    if (!invoked && targetPid != 0 && targetPid != GetCurrentProcessId()) {
        struct FindPidCtx { DWORD pid; HWND found; HWND fallback; } fctx{ targetPid, nullptr, nullptr };
        EnumWindows([](HWND h, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<FindPidCtx*>(lp);
            DWORD p = 0;
            GetWindowThreadProcessId(h, &p);
            if (p == c->pid && GetWindow(h, GW_OWNER) == nullptr &&
                (GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) == 0) {
                wchar_t titleBuf[64]{};
                GetWindowTextW(h, titleBuf, 64);
                if (IsWindowVisible(h) && titleBuf[0] != L'\0') {
                    c->found = h;
                    return FALSE;
                }
                if (!c->fallback && titleBuf[0] != L'\0') {
                    c->fallback = h;
                }
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&fctx));
        HWND best = fctx.found ? fctx.found : fctx.fallback;
        if (best) {
            ActivateSingleWindow(best);
        }
    }
}

// 呼出后台托盘浮窗（0 帧闪烁方案）：
// 彻底不再唤出原生浅色 TopLevelOverflowWindow 或显示 Shell_TrayWnd，
// 直接通过 UIA 获取后台托盘项并在中岛 ^ 正上方自绘统一液态玻璃托盘列表。
void StatusBarModule::ShowNativeTrayOverflow() {
    HideDuoQuickPopup();
    // 若原生托盘溢出浮窗已打开，发送 Esc 关闭它实现再次点击 ^ 切换收起
    HWND ovOpen = FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr);
    if (!ovOpen || !IsWindowVisible(ovOpen)) {
        ovOpen = FindWindowW(L"NotifyIconOverflowWindow", nullptr);
    }
    if (ovOpen && IsWindowVisible(ovOpen)) {
        INPUT esc[2]{};
        esc[0].type = INPUT_KEYBOARD; esc[0].ki.wVk = VK_ESCAPE;
        esc[1].type = INPUT_KEYBOARD; esc[1].ki.wVk = VK_ESCAPE; esc[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, esc, sizeof(INPUT));
        return;
    }

    if (m_trayOverflowScanInFlight.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    // 在后台线程 0 阻塞唤起 Windows 原生托盘溢出浮窗（100% 原生内容与左右键菜单，秒开无延迟）
    const float duoL = m_duoPillLocal.left;
    const float duoW = m_duoPillLocal.right - m_duoPillLocal.left;
    const float duoTop = m_duoPillLocal.top;
    const int bgWinX = m_bgWinX;
    const int bgWinY = m_bgWinY;
    const float dpiScale = m_dpiScale;
    const RECT monRect = m_monitorRect;

    std::thread([this, duoL, duoW, duoTop, bgWinX, bgWinY, dpiScale, monRect]() {
        HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        DesktopHelper::BeginTempTrayAccess();
        Sleep(35);

        bool openedNative = false;
        InvokeTrayOverflowViaUia(openedNative);

        // 若 UIA Invoke 触发后浮窗延迟几毫秒才可见，短等至多 250ms 并精准对齐到 ^ 按钮正上方
        HWND ov = nullptr;
        for (int attempt = 0; attempt < 12; ++attempt) {
            HWND c1 = FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr);
            HWND c2 = FindWindowW(L"NotifyIconOverflowWindow", nullptr);
            if (c1 && IsWindowVisible(c1)) { ov = c1; break; }
            if (c2 && IsWindowVisible(c2)) { ov = c2; break; }
            Sleep(20);
        }

        // 若 UIA 未命中，兜底用 Win+B -> Enter 唤出原生托盘溢出浮窗
        if (!ov) {
            INPUT wb[4]{};
            wb[0].type = INPUT_KEYBOARD; wb[0].ki.wVk = VK_LWIN;
            wb[1].type = INPUT_KEYBOARD; wb[1].ki.wVk = 'B';
            wb[2].type = INPUT_KEYBOARD; wb[2].ki.wVk = 'B'; wb[2].ki.dwFlags = KEYEVENTF_KEYUP;
            wb[3].type = INPUT_KEYBOARD; wb[3].ki.wVk = VK_LWIN; wb[3].ki.dwFlags = KEYEVENTF_KEYUP;
            SendInput(4, wb, sizeof(INPUT));
            Sleep(60);
            INPUT sp[2]{};
            sp[0].type = INPUT_KEYBOARD; sp[0].ki.wVk = VK_SPACE;
            sp[1].type = INPUT_KEYBOARD; sp[1].ki.wVk = VK_SPACE; sp[1].ki.dwFlags = KEYEVENTF_KEYUP;
            SendInput(2, sp, sizeof(INPUT));
            for (int attempt = 0; attempt < 15; ++attempt) {
                HWND c1 = FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr);
                HWND c2 = FindWindowW(L"NotifyIconOverflowWindow", nullptr);
                if (c1 && IsWindowVisible(c1)) { ov = c1; break; }
                if (c2 && IsWindowVisible(c2)) { ov = c2; break; }
                Sleep(20);
            }
        }

        if (ov && IsWindowVisible(ov)) {
            RECT ovRc{};
            if (GetWindowRect(ov, &ovRc)) {
                const int ovW = std::max<int>(1, ovRc.right - ovRc.left);
                const int ovH = std::max<int>(1, ovRc.bottom - ovRc.top);
                const float slotW = (duoW - 36.0f) / 6.0f;
                const float chevronCxDip = duoL + 18.0f + slotW * 0.5f;
                int tx = bgWinX + static_cast<int>(std::lround(chevronCxDip * dpiScale)) - ovW / 2;
                int ty = bgWinY + static_cast<int>(std::lround((duoTop - 12.0f) * dpiScale)) - ovH;
                const int monL = monRect.left + static_cast<int>(std::lround(10.0f * dpiScale));
                const int monR = monRect.right - static_cast<int>(std::lround(10.0f * dpiScale));
                if (monR > monL + ovW) {
                    tx = std::clamp(tx, monL, monR - ovW);
                }
                ty = std::max<int>(monRect.top + 8, ty);
                SetWindowPos(ov, HWND_TOPMOST, tx, ty, ovW, ovH, SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
            // 原生托盘浮窗（独立顶层 XAML 窗）弹出后立刻重新隐藏 Shell_TrayWnd，
            // 彻底杜绝悬停 Tooltip 或右键菜单时 explorer 刷新导致原生状态栏在右下角闪出！
            DesktopHelper::EndTempTrayAccess();
            const ULONGLONG startWait = GetTickCount64();
            while (GetTickCount64() - startWait < 30000) {
                const bool ovVis = IsWindow(ov) && IsWindowVisible(ov);
                const bool menuVis = IsNativeContextMenuOpen();
                if (!ovVis && !menuVis) {
                    break;
                }
                // 持续守护：若 explorer 在悬停/右键瞬间把原生任务栏重新设回可见，立刻压回透明隐藏
                if (HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
                    if (IsWindowVisible(tray)) {
                        const LONG_PTR ex = GetWindowLongPtrW(tray, GWL_EXSTYLE);
                        if ((ex & WS_EX_LAYERED) == 0) {
                            SetWindowLongPtrW(tray, GWL_EXSTYLE, ex | WS_EX_LAYERED);
                        }
                        SetLayeredWindowAttributes(tray, 0, 0, LWA_ALPHA);
                        ShowWindowAsync(tray, SW_HIDE);
                    }
                }
                Sleep(30);
            }
        } else {
            Sleep(200);
            DesktopHelper::EndTempTrayAccess();
        }
        if (SUCCEEDED(hrCo)) {
            CoUninitialize();
        }
        m_trayOverflowScanInFlight.store(false, std::memory_order_release);
    }).detach();
}
// 左岛宽度：唯一尺寸源，与 DrawBarItems 的排布完全同源
float StatusBarModule::LeftIslandWidthDip() const {
    // 只数左侧项：右岛那几项由 DrawTrayMorph 接管，不占左岛空间。
    // 用总项数算宽度会让左岛变宽、图标被推到右边，就是截图里那个偏挤。
    size_t n = 0;
    for (const auto& it : m_barItems) {
        if (!it.onRightSide) {
            ++n;
        }
    }
    if (n == 0) {
        return 28.0f;
    }
    const float block = static_cast<float>(n) * m_barItemSizeDip
                      + static_cast<float>(n - 1) * 8.0f;   // 与 DrawBarItems 的 kGap 一致
    return 14.0f + block + 14.0f;
}

void StatusBarModule::StartDuoAnimation(bool expand) {
    // 只要托盘或快捷浮窗处于打开状态，强制锁定中岛为展开态，严禁收起
    if (!expand && m_duoPopupHwnd != nullptr) {
        return;
    }
    if (!expand) {
        HideDuoQuickPopup();
    }
    const float targetP = expand ? 0.0f : 1.0f;
    const float dist = std::fabs(targetP - m_duoMorphP);
    if (dist < 0.001f && !m_duoAnimating) {
        m_duoTargetExpanded = expand;
        return;
    }
    m_duoAnimSettled = false;
    m_duoAnimating = true;
    m_duoTargetExpanded = expand;
    m_duoLeaveAt = 0;
    m_duoMorphFrom = m_duoMorphP;
    m_animFromT = m_rightExpandT;
    // 完整收起 1400ms / 完整反向展开 550ms；中途打断按剩余进度等比缩放时长，丝滑衔接零跳变
    const float baseDur = expand ? 0.55f : 1.40f;
    m_duoAnimDurSec = std::max(0.08f, baseDur * std::max(0.15f, dist));
    QueryPerformanceFrequency(&m_qpcFreq);
    QueryPerformanceCounter(&m_animStartQpc);
    if (m_glassBgHwnd) {
        KillTimer(m_glassBgHwnd, kTimerDuoAutoCollapse);
        if (expand) {
            SetTimer(m_glassBgHwnd, kTimerDuoHoverGuard, 50, nullptr);
        } else {
            KillTimer(m_glassBgHwnd, kTimerDuoHoverGuard);
        }
        SetTimer(m_glassBgHwnd, kTimerDuoAnim, 8, nullptr);
    }
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

bool StatusBarModule::OnRenderFrame(float dt) {
    if (!m_enabled || !m_barMode || m_fullscreenHidden || !m_d2dContext || !m_swapChain) {
        return false;
    }

    bool hoverAnimating = false;
    const float step = std::clamp(dt * 14.0f, 0.02f, 0.45f);
    if (m_itemHoverT.size() == m_barItems.size()) {
        for (size_t i = 0; i < m_itemHoverT.size(); ++i) {
            const float target = (!m_isDraggingBarItem && static_cast<int>(i) == m_hoverItem) ? 1.0f : 0.0f;
            const float diff = target - m_itemHoverT[i];
            if (std::fabs(diff) > 0.005f) {
                m_itemHoverT[i] += diff * step;
                hoverAnimating = true;
            } else {
                m_itemHoverT[i] = target;
            }
        }
    }
    // 拖拽换位时其余图标 ~150ms 平滑让位插值
    if (m_itemOffsetX.size() == m_barItems.size()) {
        const float offStep = std::clamp(dt * 18.0f, 0.04f, 0.55f);
        for (size_t i = 0; i < m_itemOffsetX.size(); ++i) {
            if (std::fabs(m_itemOffsetX[i]) > 0.15f) {
                m_itemOffsetX[i] *= (1.0f - offStep);
                hoverAnimating = true;
            } else {
                m_itemOffsetX[i] = 0.0f;
            }
        }
    }
    // 中岛 6 槽位悬停玻璃高亮插值
    for (int s = 0; s < 6; ++s) {
        const float target = (m_duoTargetExpanded && m_duoHoverSlot == s) ? 1.0f : 0.0f;
        const float diff = target - m_duoSlotHoverT[s];
        if (std::fabs(diff) > 0.005f) {
            m_duoSlotHoverT[s] += diff * step;
            hoverAnimating = true;
        } else {
            m_duoSlotHoverT[s] = target;
        }
    }

    const bool wasDuoAnimating = m_duoAnimating;
    if (m_duoAnimating) {
        StepDuoAnimation();
    }

    // 240Hz 级固定微步长弹簧物理驱动液态玻璃悬浮横向胶囊透镜（受 bulgeEffect 开关控制）
    std::optional<LensTarget> lensTarget;
    const bool bulgeOn = !m_ctx || m_ctx->ConfigMgr().Config().bulgeEffect;
    if (bulgeOn && !m_isDraggingBarItem && m_hoverItem >= 0 && m_hoverItem < static_cast<int>(m_barItems.size())) {
        const auto& it = m_barItems[static_cast<size_t>(m_hoverItem)];
        if (!it.onRightSide && it.rect.right > it.rect.left) {
            LensTarget lt{};
            lt.centerX = ((it.rect.left + it.rect.right) * 0.5f) * m_dpiScale;
            lt.centerY = ((m_leftPillLocal.top + m_leftPillLocal.bottom) * 0.5f) * m_dpiScale;
            const float pillH = (m_leftPillLocal.bottom - m_leftPillLocal.top);
            const float hDip = std::min(44.0f, pillH - 4.0f);
            const float wDip = std::max(64.0f, hDip * 1.42f);
            lt.width = wDip * m_dpiScale;
            lt.height = hDip * m_dpiScale;
            lt.cornerRadius = (hDip * 0.5f) * m_dpiScale;
            lensTarget = lt;
        }
    } else if (bulgeOn &&
               m_duoTargetExpanded && m_duoHoverSlot >= 0 && m_duoHoverSlot < 6 &&
               m_duoPillLocal.right > m_duoPillLocal.left + 40.0f) {
        const float duoW = m_duoPillLocal.right - m_duoPillLocal.left;
        const float slotW = (duoW - 36.0f) / 6.0f;
        const float pillH = (m_duoPillLocal.bottom - m_duoPillLocal.top);
        const float hDip = std::min(42.0f, pillH - 6.0f);
        const float wDip = std::max(58.0f, std::max(slotW + 10.0f, hDip * 1.35f));
        LensTarget lt{};
        lt.centerX = (m_duoPillLocal.left + 18.0f + (static_cast<float>(m_duoHoverSlot) + 0.5f) * slotW) * m_dpiScale;
        lt.centerY = ((m_duoPillLocal.top + m_duoPillLocal.bottom) * 0.5f) * m_dpiScale;
        lt.width = wDip * m_dpiScale;
        lt.height = hDip * m_dpiScale;
        lt.cornerRadius = (hDip * 0.5f) * m_dpiScale;
        lensTarget = lt;
    }
    const bool lensAnimating = m_lensEffect.UpdatePhysics(dt, lensTarget);
    const bool hotReloaded = m_lensEffect.TryHotReload();

    const bool hasFlashing = (m_ctx && m_ctx->HasAnyFlashingApp());
    if (wasDuoAnimating || m_duoAnimating || hoverAnimating || lensAnimating || hotReloaded || m_barDirty) {
        m_barDirty = false;
        RenderBarFrame();
        if (m_hitRgnPendingSync) {
            m_hitRgnPendingSync = false;
            SyncBarHitWindow(true);
        }
    }
    // 禁止用 hasFlashing 驱动 240Hz VSync 空转！有闪烁提醒时交由 kTimerBarTick 轻呼吸，彻底恢复真空闲 0% CPU
    (void)hasFlashing;
    return m_duoAnimating || hoverAnimating || lensAnimating;
}

void StatusBarModule::StepDuoAnimation() {
    if (!m_duoAnimating) {
        if (m_glassBgHwnd) {
            KillTimer(m_glassBgHwnd, kTimerDuoAnim);
        }
        return;
    }
    if (!m_qpcFreq.QuadPart) {
        QueryPerformanceFrequency(&m_qpcFreq);
    }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const double elapsed = static_cast<double>(now.QuadPart - m_animStartQpc.QuadPart)
                         / static_cast<double>(m_qpcFreq.QuadPart);

    // 统一双向可打断时间轴：m_duoMorphP ∈ [0.0 展开, 1.0 收起]
    // 收起总长 1400ms / 反向展开 550ms，外框在阶段 3 (p ∈ [0.38, 1.00]) 按 cubic-bezier(0.22, 1.0, 0.36, 1.0) 无过冲缩放
    const float dur = std::max(0.05f, m_duoAnimDurSec);
    const float targetP = m_duoTargetExpanded ? 0.0f : 1.0f;
    const float k = std::clamp(static_cast<float>(elapsed / dur), 0.0f, 1.0f);
    // 反向展开时对进度本身应用长尾减速曲线；正向收起时保持线性时间轴以便精确匹配 0.28/0.38/1.00 三阶段节点
    const float prog = m_duoTargetExpanded
        ? CubicBezierEase(k, 0.22f, 1.0f, 0.36f, 1.0f)
        : k;
    m_duoMorphP = std::clamp(m_duoMorphFrom + (targetP - m_duoMorphFrom) * prog, 0.0f, 1.0f);
    m_rightExpandT = 1.0f - m_duoMorphP;

    const float s3Raw = std::clamp((m_duoMorphP - 0.38f) / 0.62f, 0.0f, 1.0f);
    const float s3Ease = CubicBezierEase(s3Raw, 0.22f, 1.0f, 0.36f, 1.0f);
    m_duoW = std::clamp(256.0f + (52.0f - 256.0f) * s3Ease, 52.0f, 256.0f);

    if (k >= 1.0f) {
        m_duoMorphP = targetP;
        m_rightExpandT = 1.0f - targetP;
        m_duoW = m_duoTargetExpanded ? 256.0f : 52.0f;
        m_duoAnimating = false;
        if (m_glassBgHwnd) {
            KillTimer(m_glassBgHwnd, kTimerDuoAnim);
        }
        if (m_duoTargetExpanded) {
            m_duoAnimSettled = true;
            // 展开完成后挂 TME_LEAVE 并确保 50ms 联合热区守卫生效（收起时自动 KillTimer -> 0 空闲 CPU）
            if (m_duoHitHwnd) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = m_duoHitHwnd;
                TrackMouseEvent(&tme);
                m_trackingLeave = true;
            }
            if (m_glassBgHwnd) {
                SetTimer(m_glassBgHwnd, kTimerDuoHoverGuard, 50, nullptr);
            }
        } else {
            m_duoAnimSettled = false;
            m_trackingLeave = false;
            m_duoLeaveAt = 0;
            if (m_glassBgHwnd) {
                KillTimer(m_glassBgHwnd, kTimerDuoHoverGuard);
                KillTimer(m_glassBgHwnd, kTimerDuoAutoCollapse);
            }
        }
    }
}

float StatusBarModule::RightIslandWidthDip(bool expanded) const {
    // 收起态只有时间 + 日期 + 电池；展开态再塞入 中/Wi-Fi/音量
    int trayCount = 0;
    for (const auto& it : m_barItems) {
        if (it.onRightSide) {
            ++trayCount;
        }
    }
    const float alpha = expanded ? 1.0f : 0.0f;
    (void)alpha;

    const float leftPad = 14.0f;
    const float iconStep = 12.0f;       // 图标间距统一 12

    // 收起态固定留一个电池位；展开态按实际数量
        float iconsW = 0.0f;
    if (expanded) {
        iconsW = trayCount > 0
            ? trayCount * m_barItemSizeDip + (trayCount - 1) * iconStep
            : 0.0f;
    } else {
        // 收起态整块托盘收缩成一个 22x22 组合徽标
        iconsW = 22.0f;
    }

    return leftPad + 84.0f + (iconsW > 0.0f ? (10.0f + iconsW) : 0.0f) + 16.0f;
}

void StatusBarModule::DrawIslandGlass(const D2D1_RECT_F& rect, float radius, float alpha) {
    if (!m_d2dContext || !m_ctx || alpha <= 0.004f) {
        return;
    }
    using Microsoft::WRL::ComPtr;
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rect, radius, radius);

    // 1. 柔和悬浮阴影
    for (int i = 0; i < 4; ++i) {
        const float spread = 0.8f + static_cast<float>(i) * 1.25f;
        const float op = (0.11f - static_cast<float>(i) * 0.022f) * alpha;
        if (op <= 0.0f) continue;
        ComPtr<ID2D1SolidColorBrush> sh;
        if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, op), &sh))) {
            const D2D1_RECT_F sr = D2D1::RectF(rect.left - spread, rect.top - spread * 0.25f + 3.0f,
                                               rect.right + spread, rect.bottom + spread + 3.0f);
            m_d2dContext->DrawRoundedRectangle(D2D1::RoundedRect(sr, radius + spread, radius + spread), sh.Get(), 3.0f);
        }
    }

    // 2. 真圆角裁切：接入 3 级 GPU Dual-Kawase 实时模糊背景（壁纸 + WGC 重叠窗口），彻底告别廉价透明灰条
    ComPtr<ID2D1RoundedRectangleGeometry> clipGeo;
    ComPtr<ID2D1Layer> clipLayer;
    bool layerOn = false;
    if (SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreateRoundedRectangleGeometry(rr, &clipGeo)) &&
        SUCCEEDED(m_d2dContext->CreateLayer(&clipLayer))) {
        m_d2dContext->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), clipGeo.Get()), clipLayer.Get());
        layerOn = true;
    }

    if (m_blurredBackdropD2dBmp && m_lensTargetW == static_cast<UINT>(m_bgW) && m_lensTargetH == static_cast<UINT>(m_bgH)) {
        // 1:1 采样 Dual-Kawase 实时模糊底图（支持身后动态窗口实时模糊折射）
        m_d2dContext->DrawBitmap(m_blurredBackdropD2dBmp.Get(), rect, alpha * 0.96f,
                                 D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, rect);
    } else if (ID2D1Bitmap1* wp = m_ctx->Graphics().SharpWallpaper() ? m_ctx->Graphics().SharpWallpaper() : m_ctx->Graphics().BlurredWallpaper()) {
        const float monW = static_cast<float>(std::max(1L, m_monitorRect.right - m_monitorRect.left));
        const float monH = static_cast<float>(std::max(1L, m_monitorRect.bottom - m_monitorRect.top));
        const D2D1_SIZE_F bsz = wp->GetSize();
        const float u0 = std::clamp((static_cast<float>(m_bgWinX - m_monitorRect.left) + rect.left * m_dpiScale) / monW, 0.0f, 1.0f);
        const float v0 = std::clamp((static_cast<float>(m_bgWinY - m_monitorRect.top) + rect.top * m_dpiScale) / monH, 0.0f, 1.0f);
        const float u1 = std::clamp((static_cast<float>(m_bgWinX - m_monitorRect.left) + rect.right * m_dpiScale) / monW, 0.0f, 1.0f);
        const float v1 = std::clamp((static_cast<float>(m_bgWinY - m_monitorRect.top) + rect.bottom * m_dpiScale) / monH, 0.0f, 1.0f);
        if (u1 > u0 && v1 > v0) {
            m_d2dContext->DrawBitmap(wp, rect, alpha * 0.94f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
                                     D2D1::RectF(u0 * bsz.width, v0 * bsz.height, u1 * bsz.width, v1 * bsz.height));
        }
    }

    // 主题色板面纱 + 柔和顶部受光渐变（支持 Frost / Deep Teal / Obsidian / Sand / ClearGlass）
    const ThemePalette pal = m_ctx->CurrentThemePalette();
    ComPtr<ID2D1SolidColorBrush> veilBr;
    D2D1_COLOR_F surfCol = pal.surfaceFill;
    surfCol.a *= alpha;
    if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(surfCol, &veilBr))) {
        m_d2dContext->FillRoundedRectangle(rr, veilBr.Get());
    }
    {
        D2D1_COLOR_F sheenCol = pal.topSheen;
        sheenCol.a *= alpha;
        D2D1_GRADIENT_STOP sheenStops[2]{
            { 0.0f, sheenCol },
            { 1.0f, D2D1::ColorF(sheenCol.r, sheenCol.g, sheenCol.b, 0.0f) }
        };
        ComPtr<ID2D1GradientStopCollection> col;
        if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(sheenStops, 2, &col))) {
            const D2D1_RECT_F topBand = D2D1::RectF(rect.left, rect.top, rect.right, rect.top + 16.0f);
            ComPtr<ID2D1LinearGradientBrush> br;
            if (SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(topBand.left, topBand.top),
                                                        D2D1::Point2F(topBand.left, topBand.bottom)),
                    col.Get(), &br))) {
                m_d2dContext->FillRectangle(topBand, br.Get());
            }
        }
    }

    if (layerOn) {
        m_d2dContext->PopLayer();
    }

    // 3. 外圈压边 + 内圈顶部微光描边（跟随主题色板）
    ComPtr<ID2D1SolidColorBrush> darkRim;
    D2D1_COLOR_F outerCol = pal.outerStroke;
    outerCol.a *= alpha;
    if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(outerCol, &darkRim))) {
        m_d2dContext->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(rect.left + 0.45f, rect.top + 0.45f, rect.right - 0.45f, rect.bottom - 0.45f),
                              std::max(radius - 0.45f, 1.0f), std::max(radius - 0.45f, 1.0f)),
            darkRim.Get(), 0.85f);
    }
    D2D1_COLOR_F hiTop = pal.innerHighlightTop;
    hiTop.a *= alpha;
    D2D1_COLOR_F hiBot = pal.innerHighlightBot;
    hiBot.a *= alpha;
    D2D1_GRADIENT_STOP rimStops[3]{
        { 0.0f,  hiTop },
        { 0.35f, D2D1::ColorF(hiTop.r, hiTop.g, hiTop.b, hiTop.a * 0.25f) },
        { 1.0f,  hiBot }
    };
    ComPtr<ID2D1GradientStopCollection> rimCol;
    if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(rimStops, 3, &rimCol))) {
        ComPtr<ID2D1LinearGradientBrush> rimBr;
        if (SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(rect.left, rect.top), D2D1::Point2F(rect.left, rect.bottom)),
                rimCol.Get(), &rimBr))) {
            m_d2dContext->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(rect.left + 1.1f, rect.top + 1.1f, rect.right - 1.1f, rect.bottom - 1.1f),
                                  std::max(radius - 1.1f, 1.0f), std::max(radius - 1.1f, 1.0f)),
                rimBr.Get(), 0.75f);
        }
    }
}
void StatusBarModule::DrawBarStartGlyph(const D2D1_RECT_F& rect) {
    const D2D1_COLOR_F col = m_ctx ? m_ctx->CurrentThemePalette().textPrimary : D2D1::ColorF(0.97f, 0.98f, 1.0f, 0.95f);
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br;
    if (FAILED(m_d2dContext->CreateSolidColorBrush(col, &br))) {
        return;
    }
    // Windows 徽标：2x2 四个方块
    const float w = rect.right - rect.left;
    const float h = rect.bottom - rect.top;
    const float tile = w * 0.36f;
    const float gap = w * 0.08f;
    const float left = rect.left + (w - (tile * 2 + gap)) * 0.5f;
    const float top = rect.top + (h - (tile * 2 + gap)) * 0.5f;
    const float r = std::max(1.0f, tile * 0.14f);
    m_d2dContext->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(left, top, left + tile, top + tile), r, r), br.Get());
    m_d2dContext->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(left + tile + gap, top, left + tile * 2 + gap, top + tile), r, r), br.Get());
    m_d2dContext->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(left, top + tile + gap, left + tile, top + tile * 2 + gap), r, r), br.Get());
    m_d2dContext->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(left + tile + gap, top + tile + gap,
                                      left + tile * 2 + gap, top + tile * 2 + gap), r, r), br.Get());
}

void StatusBarModule::DrawBarTrayGlyph(const D2D1_RECT_F& rect, int glyph) {
    auto brush = [&](float a) -> Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> {
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br;
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.96f, 0.98f, 1.0f, a), &br);
        return br;
    };
    auto main = brush(0.92f);
    if (!main) {
        return;
    }

    const float w = rect.right - rect.left;
    const float h = rect.bottom - rect.top;
    const float cx = (rect.left + rect.right) * 0.5f;
    const float cy = (rect.top + rect.bottom) * 0.5f;
    // 托盘图标整体比应用图标小一号，才有"系统区域"的分量感
    const float s = std::min(w, h) * 0.62f;
    const float stroke = std::max(1.15f, s * 0.055f);
    auto line = [&](D2D1_POINT_2F a, D2D1_POINT_2F b, ID2D1Brush* b2) {
        m_d2dContext->DrawLine(a, b, b2, stroke);
    };

    if (glyph == 1) {
        // 音量：喇叭轮廓 + 两道右开圆弧（只开弧，不闭合）
        const float bodyW = s * 0.24f;
        const float bodyH = s * 0.34f;
        const float bx = cx - s * 0.46f;
        line(D2D1::Point2F(bx, cy - bodyH * 0.5f), D2D1::Point2F(bx + bodyW, cy - bodyH * 0.5f), main.Get());
        line(D2D1::Point2F(bx + bodyW, cy - bodyH * 0.5f), D2D1::Point2F(bx + bodyW, cy + bodyH * 0.5f), main.Get());
        line(D2D1::Point2F(bx + bodyW, cy + bodyH * 0.5f), D2D1::Point2F(bx, cy + bodyH * 0.5f), main.Get());
        line(D2D1::Point2F(bx, cy + bodyH * 0.5f), D2D1::Point2F(bx, cy - bodyH * 0.5f), main.Get());
        // 喇叭口
        line(D2D1::Point2F(bx + bodyW, cy - bodyH * 0.5f), D2D1::Point2F(cx - s * 0.16f, cy - s * 0.40f), main.Get());
        line(D2D1::Point2F(cx - s * 0.16f, cy - s * 0.40f), D2D1::Point2F(cx - s * 0.16f, cy + s * 0.40f), main.Get());
        line(D2D1::Point2F(cx - s * 0.16f, cy + s * 0.40f), D2D1::Point2F(bx + bodyW, cy + bodyH * 0.5f), main.Get());
        // 声波：两道同心短弧
        for (int k = 1; k <= 2; ++k) {
            const float r = s * (0.12f + 0.17f * k);
            const float ang = 0.62f;
            Microsoft::WRL::ComPtr<ID2D1PathGeometry> geo;
            if (FAILED(m_ctx->Graphics().D2DFactory()->CreatePathGeometry(&geo))) {
                continue;
            }
            Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(geo->Open(&sink))) {
                continue;
            }
            const D2D1_POINT_2F c = D2D1::Point2F(cx - s * 0.06f, cy);
            const D2D1_POINT_2F p0 = D2D1::Point2F(c.x + r * std::cos(-ang), c.y + r * std::sin(-ang));
            const D2D1_POINT_2F p1 = D2D1::Point2F(c.x + r * std::cos(ang), c.y + r * std::sin(ang));
            sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddArc(D2D1::ArcSegment(p1, D2D1::SizeF(r, r), 0.0f,
                                          D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->Close();
            m_d2dContext->DrawGeometry(geo.Get(), main.Get(), stroke);
        }
        return;
    }

    if (glyph == 2) {
        // Wi-Fi：三段同心上凸圆弧 + 底部一个小圆点。
        // 之前错在把圆心当起点再闭合，结果画成了实心楔形。
        const D2D1_POINT_2F c = D2D1::Point2F(cx, cy + s * 0.34f);
        for (int k = 0; k < 3; ++k) {
            const float r = s * (0.26f + 0.22f * k);
            const float half = 0.68f;   // 半角（弧度）
            const D2D1_POINT_2F p0 = D2D1::Point2F(c.x - r * std::sin(half), c.y - r * std::cos(half));
            const D2D1_POINT_2F p1 = D2D1::Point2F(c.x + r * std::sin(half), c.y - r * std::cos(half));
            Microsoft::WRL::ComPtr<ID2D1PathGeometry> geo;
            if (FAILED(m_ctx->Graphics().D2DFactory()->CreatePathGeometry(&geo))) {
                continue;
            }
            Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(geo->Open(&sink))) {
                continue;
            }
            sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddArc(D2D1::ArcSegment(p1, D2D1::SizeF(r, r), 0.0f,
                                          D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->Close();
            m_d2dContext->DrawGeometry(geo.Get(), main.Get(), stroke);
        }
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> dotBr = brush(0.92f);
        if (dotBr) {
            m_d2dContext->FillEllipse(
                D2D1::Ellipse(c, stroke * 1.15f, stroke * 1.15f), dotBr.Get());
        }
        return;
    }

    if (glyph == 3) {
        // 电池：横置外壳 + 右侧正极 + 内部电量条
        const float bw = s * 0.86f;
        const float bh = s * 0.44f;
        const D2D1_RECT_F shell = D2D1::RectF(cx - bw * 0.5f - s * 0.05f, cy - bh * 0.5f,
                                              cx + bw * 0.5f - s * 0.05f, cy + bh * 0.5f);
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(shell, bh * 0.22f, bh * 0.22f);
        m_d2dContext->DrawRoundedRectangle(rr, main.Get(), stroke);
        // 正极
        const float tipW = s * 0.06f;
        const float tipH = bh * 0.40f;
        m_d2dContext->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(shell.right + s * 0.015f, cy - tipH * 0.5f,
                                          shell.right + s * 0.015f + tipW, cy + tipH * 0.5f),
                              tipW * 0.4f, tipW * 0.4f),
            main.Get());
        // 内部电量条（约 70%）
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> fillBr = brush(0.88f);
        if (fillBr) {
            const float inset = stroke * 1.1f;
            const float fullW = (shell.right - shell.left) - inset * 2.0f;
            m_d2dContext->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(shell.left + inset, shell.top + inset,
                                shell.left + inset + fullW * 0.70f, shell.bottom - inset),
                    bh * 0.10f, bh * 0.10f),
                fillBr.Get());
        }
        return;
    }

    if (glyph == 4) {
        // 输入法状态：中文用"中"，英文用"英"
        if (!m_barTrayFormat) {
            HRESULT hr = m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
                L"Microsoft YaHei UI", nullptr,
                DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                12.0f, L"zh-CN", &m_barTrayFormat);
            if (FAILED(hr)) {
                m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
                    L"Segoe UI", nullptr,
                    DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                    12.0f, L"zh-CN", &m_barTrayFormat);
            }
            if (m_barTrayFormat) {
                m_barTrayFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                m_barTrayFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            }
        }
        if (m_barTrayFormat) {
            const wchar_t* txt = m_imeChinese ? L"中" : L"英";
            const D2D1_RECT_F box = D2D1::RectF(cx - s * 0.5f, cy - s * 0.5f,
                                                cx + s * 0.5f, cy + s * 0.5f);
            m_d2dContext->DrawTextW(txt, 1, m_barTrayFormat.Get(), box, main.Get());
        }
        return;
    }
}
void StatusBarModule::DrawTrayMorph(float /*t*/) {
    // Duo 同款三阶段几何形变动画（p = m_duoMorphP ∈ [0.0 展开态, 1.0 收起态]）：
    // 阶段 1 (p ∈ [0.00, 0.28])：左 4 图标右到左错峰 25ms 压缩淡变为 4 个半径 2.0px 实心圆点；电池淡出填充并水平缩成 2.4×13 圆头竖线
    // 阶段 2 (p ∈ [0.28, 0.38])：竖线向右下轻沉 2px 并弯曲成贴合半径 R=14.5px 的 22° 圆头短弧
    // 阶段 3 (p ∈ [0.38, 1.00])：短弧沿逆时针 CCW 绕实时 Wi-Fi 中心旋转（4点→12点→9点→6点→3点→12点→7:30），
    //                            过 8 点后拉伸至 255° 开环（底留 105° 缺口）；4 圆点沿二阶贝塞尔弧线错峰入轨（58°/79°/101°/122°）
    if (!m_d2dContext || !m_ctx) {
        return;
    }
    using Microsoft::WRL::ComPtr;
    const float p = std::clamp(m_duoMorphP, 0.0f, 1.0f);

    if (!m_roundStrokeStyle) {
        D2D1_STROKE_STYLE_PROPERTIES props{};
        props.startCap = D2D1_CAP_STYLE_ROUND;
        props.endCap = D2D1_CAP_STYLE_ROUND;
        props.dashCap = D2D1_CAP_STYLE_ROUND;
        props.lineJoin = D2D1_LINE_JOIN_ROUND;
        props.miterLimit = 2.0f;
        props.dashStyle = D2D1_DASH_STYLE_SOLID;
        m_ctx->Graphics().D2DFactory()->CreateStrokeStyle(props, nullptr, 0, &m_roundStrokeStyle);
    }

    const float cx = (m_duoPillLocal.left + m_duoPillLocal.right) * 0.5f;
    const float cy = (m_duoPillLocal.top + m_duoPillLocal.bottom) * 0.5f;
    const float duoL = m_duoPillLocal.left;
    const float duoR = m_duoPillLocal.right;
    const float slotW = (duoR - duoL - 36.0f) / 6.0f;
    auto slotCenter = [&](int i) {
        return duoL + 18.0f + (static_cast<float>(i) + 0.5f) * slotW;
    };
    const float exTray    = slotCenter(0);
    const float exIme     = slotCenter(1);
    const float exBright  = slotCenter(2);
    const float exVolume  = slotCenter(3);
    const float exWifi    = slotCenter(4);
    const float exBattery = slotCenter(5);

    auto lerp = [](float a, float b, float k) { return a + (b - a) * k; };
    auto strokeBrush = [&](float a) -> ComPtr<ID2D1SolidColorBrush> {
        ComPtr<ID2D1SolidColorBrush> b;
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, std::clamp(a, 0.0f, 1.0f)), &b);
        return b;
    };
    auto shadowBrush = [&](float a) -> ComPtr<ID2D1SolidColorBrush> {
        ComPtr<ID2D1SolidColorBrush> b;
        m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, std::clamp(a, 0.0f, 1.0f)), &b);
        return b;
    };
    // 逆时针（CCW）圆弧绘制：aStartDeg 逆时针扫向 aEndDeg（要求 aEndDeg <= aStartDeg）
    auto drawArcCcw = [&](float ccx, float ccy, float r, float aStartDeg, float aEndDeg,
                          ID2D1Brush* brush, float w) {
        constexpr float kDeg2Rad = 3.14159265f / 180.0f;
        const float span = std::fabs(aStartDeg - aEndDeg);
        if (span < 0.2f || r < 0.5f) return;
        const float a0 = aStartDeg * kDeg2Rad;
        const float a1 = aEndDeg * kDeg2Rad;
        ComPtr<ID2D1PathGeometry> geo;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(m_ctx->Graphics().D2DFactory()->CreatePathGeometry(&geo)) || FAILED(geo->Open(&sink))) {
            return;
        }
        sink->BeginFigure(D2D1::Point2F(ccx + r * std::cos(a0), ccy + r * std::sin(a0)),
                          D2D1_FIGURE_BEGIN_HOLLOW);
        D2D1_ARC_SEGMENT seg{};
        seg.point = D2D1::Point2F(ccx + r * std::cos(a1), ccy + r * std::sin(a1));
        seg.size = D2D1::SizeF(r, r);
        seg.rotationAngle = 0.0f;
        seg.sweepDirection = D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE;
        seg.arcSize = (span > 180.0f) ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL;
        sink->AddArc(&seg);
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        sink->Close();
        m_d2dContext->DrawGeometry(geo.Get(), brush, w, m_roundStrokeStyle.Get());
    };
    auto drawArcCw = [&](float ccx, float ccy, float r, float a0, float a1,
                         ID2D1Brush* brush, float w) {
        ComPtr<ID2D1PathGeometry> geo;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(m_ctx->Graphics().D2DFactory()->CreatePathGeometry(&geo)) || FAILED(geo->Open(&sink))) {
            return;
        }
        sink->BeginFigure(D2D1::Point2F(ccx + r * std::cos(a0), ccy + r * std::sin(a0)),
                          D2D1_FIGURE_BEGIN_HOLLOW);
        D2D1_ARC_SEGMENT seg{};
        seg.point = D2D1::Point2F(ccx + r * std::cos(a1), ccy + r * std::sin(a1));
        seg.size = D2D1::SizeF(r, r);
        seg.rotationAngle = 0.0f;
        seg.sweepDirection = D2D1_SWEEP_DIRECTION_CLOCKWISE;
        seg.arcSize = (std::fabs(a1 - a0) > 3.14159265f) ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL;
        sink->AddArc(&seg);
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        sink->Close();
        m_d2dContext->DrawGeometry(geo.Get(), brush, w, m_roundStrokeStyle.Get());
    };

    constexpr float PI = 3.14159265f;
    constexpr float kRingR = 14.5f;             // 外环轨道半径（14px~16px）
    constexpr float kArcStroke = 1.65f;
    constexpr float kWifiW = 1.35f;
    constexpr float kWifiBaseY = 4.6f;
    constexpr float kWifiDotR = 1.15f;
    constexpr float kWifiR[3] = { 3.6f, 6.2f, 8.8f };
    constexpr float kOrbitDotDeg[4] = { 58.0f, 79.0f, 101.0f, 122.0f }; // 底部 105° 缺口等角距落位
    constexpr float kShadowDy = 1.0f;

    auto drawWifiAt = [&](float wx, float wy, float alpha) {
        if (alpha <= 0.01f) return;
        const float halfA = 40.0f * PI / 180.0f;
        const float aS = -PI * 0.5f - halfA;
        const float aE = -PI * 0.5f + halfA;
        auto br = strokeBrush(alpha);
        auto sh = shadowBrush(0.45f * alpha);
        if (!br) return;
        if (sh) {
            for (int k = 0; k < 3; ++k) drawArcCw(wx, wy + kShadowDy, kWifiR[k], aS, aE, sh.Get(), kWifiW);
            m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(wx, wy + kShadowDy), kWifiDotR, kWifiDotR), sh.Get());
        }
        for (int k = 0; k < 3; ++k) drawArcCw(wx, wy, kWifiR[k], aS, aE, br.Get(), kWifiW);
        m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(wx, wy), kWifiDotR, kWifiDotR), br.Get());
    };

    // ===== 纯静态收起态（p >= 0.999）：255° 上方开环（4:30~7:30）+ 底部 4 点入轨（58°/79°/101°/122°）+ 居中 Wi-Fi =====
    if (p >= 0.999f) {
        auto sh = shadowBrush(0.55f);
        auto br = strokeBrush(0.98f);
        if (sh) drawArcCcw(cx, cy + 1.1f, kRingR, 37.5f, -217.5f, sh.Get(), kArcStroke);
        if (br) drawArcCcw(cx, cy, kRingR, 37.5f, -217.5f, br.Get(), kArcStroke);
        for (int k = 0; k < 4; ++k) {
            const float rad = kOrbitDotDeg[k] * PI / 180.0f;
            const float px = cx + kRingR * std::cos(rad);
            const float py = cy + kRingR * std::sin(rad);
            if (sh) m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px, py + 1.1f), 1.45f, 1.45f), sh.Get());
            if (br) m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px, py), 1.45f, 1.45f), br.Get());
        }
        drawWifiAt(cx, cy + kWifiBaseY, 1.0f);
        return;
    }

    // 延迟创建 Fluent / Lightning / IME 字体
    if (!m_duoFluentFormat && m_ctx && m_ctx->Graphics().DWriteFactory()) {
        auto* dw = m_ctx->Graphics().DWriteFactory();
        if (FAILED(dw->CreateTextFormat(L"Segoe Fluent Icons", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 15.0f, L"en-US", &m_duoFluentFormat)) || !m_duoFluentFormat) {
            dw->CreateTextFormat(L"Segoe MDL2 Assets", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 15.0f, L"en-US", &m_duoFluentFormat);
        }
        if (m_duoFluentFormat) {
            m_duoFluentFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_duoFluentFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    if (!m_duoLightningFormat && m_ctx && m_ctx->Graphics().DWriteFactory()) {
        auto* dw = m_ctx->Graphics().DWriteFactory();
        if (FAILED(dw->CreateTextFormat(L"Segoe Fluent Icons", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 8.5f, L"en-US", &m_duoLightningFormat)) || !m_duoLightningFormat) {
            dw->CreateTextFormat(L"Segoe MDL2 Assets", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 8.5f, L"en-US", &m_duoLightningFormat);
        }
        if (m_duoLightningFormat) {
            m_duoLightningFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_duoLightningFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    if (!m_duoImeFormat && m_ctx && m_ctx->Graphics().DWriteFactory()) {
        m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
            L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_MEDIUM,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13.5f, L"zh-CN", &m_duoImeFormat);
        if (m_duoImeFormat) {
            m_duoImeFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_duoImeFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }

    auto drawFluentGlyph = [&](wchar_t ch, float gx, float gy, float alpha) {
        if (!m_duoFluentFormat || alpha <= 0.01f) return;
        const D2D1_RECT_F box = D2D1::RectF(gx - 14.0f, gy - 14.0f, gx + 14.0f, gy + 14.0f);
        auto sh = shadowBrush(0.45f * alpha);
        if (sh) {
            m_d2dContext->DrawTextW(&ch, 1, m_duoFluentFormat.Get(),
                D2D1::RectF(box.left, box.top + kShadowDy, box.right, box.bottom + kShadowDy), sh.Get());
        }
        auto br = strokeBrush(0.94f * alpha);
        if (br) m_d2dContext->DrawTextW(&ch, 1, m_duoFluentFormat.Get(), box, br.Get());
    };

    // ---- 0. 展开态 6 槽位悬停玻璃高亮块（仅在展开态附近显示）----
    const float hoverFade = std::clamp(1.0f - p / 0.12f, 0.0f, 1.0f);
    if (hoverFade > 0.01f) {
        for (int s = 0; s < 6; ++s) {
            if (m_duoSlotHoverT[s] > 0.01f) {
                const float scx = slotCenter(s);
                ComPtr<ID2D1SolidColorBrush> hb;
                if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(
                        D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f * m_duoSlotHoverT[s] * hoverFade), &hb))) {
                    m_d2dContext->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(scx - 17.0f, cy - 17.0f, scx + 17.0f, cy + 17.0f), 10.0f, 10.0f),
                        hb.Get());
                }
            }
        }
    }

    // ---- 1. 实时 Wi-Fi 中心：阶段 1/2 保持在槽位 4，阶段 3 平滑平移至收起态圆心 cx ----
    const float s3Raw = std::clamp((p - 0.38f) / 0.62f, 0.0f, 1.0f);
    const float s3Ease = CubicBezierEase(s3Raw, 0.22f, 1.0f, 0.36f, 1.0f);
    const float wifiX = lerp(exWifi, cx, s3Ease);
    {
        const float fluentA = std::clamp(1.0f - s3Raw * 2.6f, 0.0f, 1.0f);
        const float arcA = std::clamp(s3Raw * 2.2f, 0.0f, 1.0f);
        if (fluentA > 0.01f) drawFluentGlyph(L'\uE701', wifiX, cy, fluentA);
        if (arcA > 0.01f) drawWifiAt(wifiX, cy + kWifiBaseY, arcA);
    }

    // ---- 2. 左侧 4 图标（^ / 中 / ☀ / 🔊）→ 阶段 1 右到左错峰 25ms 压点 → 阶段 3 沿二阶贝塞尔入轨 ----
    {
        const float baseY = cy + 5.0f;
        const float slotXs[4] = { exTray, exIme, exBright, exVolume };
        const wchar_t volGlyph = m_audio.IsMuted() ? L'\uE74F'
            : (m_audio.Volume() <= 0.01f ? L'\uE992' : (m_audio.Volume() <= 0.33f ? L'\uE993' : (m_audio.Volume() <= 0.66f ? L'\uE994' : L'\uE995')));

        for (int i = 0; i < 4; ++i) {
            // 从右到左错峰 25ms（25 / 1400 ≈ 0.01786）：i=3 先动，i=0 最后
            const float delayP = static_cast<float>(3 - i) * 0.01786f;
            const float localP1 = std::clamp((p - delayP) / (0.28f - 0.054f), 0.0f, 1.0f);
            const float e1 = CubicBezierEase(localP1, 0.22f, 1.0f, 0.36f, 1.0f);

            // 图标压缩淡出（scaleY 1.0 -> 0.22, alpha 1.0 -> 0.0）
            const float iconA = std::clamp(1.0f - e1 * 1.25f, 0.0f, 1.0f);
            if (iconA > 0.01f) {
                const float sy = lerp(1.0f, 0.22f, e1);
                const float ix = slotXs[i];
                const float iy = lerp(cy, baseY, e1);
                D2D1_MATRIX_3X2_F prevXf{};
                m_d2dContext->GetTransform(&prevXf);
                m_d2dContext->SetTransform(D2D1::Matrix3x2F::Scale(1.0f, sy, D2D1::Point2F(ix, iy)) * prevXf);
                if (i == 0) drawFluentGlyph(L'\uE70E', ix, iy, iconA);
                else if (i == 1 && m_duoImeFormat) {
                    const wchar_t* label = m_imeChinese ? L"中" : L"EN";
                    const D2D1_RECT_F box = D2D1::RectF(ix - 16.0f, iy - 12.0f, ix + 16.0f, iy + 12.0f);
                    auto tb = strokeBrush(0.92f * iconA);
                    if (tb) m_d2dContext->DrawTextW(label, static_cast<UINT32>(wcslen(label)), m_duoImeFormat.Get(), box, tb.Get());
                } else if (i == 2) drawFluentGlyph(L'\uE706', ix, iy, iconA);
                else if (i == 3) drawFluentGlyph(volGlyph, ix, iy, iconA);
                m_d2dContext->SetTransform(prevXf);
            }

            // 交叉淡变为半径 2.0px 实心圆点，并在阶段 3 短弧扫过左下方后从右到左错峰沿二阶贝塞尔入轨
            const float dotA = std::clamp((e1 - 0.35f) / 0.55f, 0.0f, 1.0f);
            if (dotA > 0.01f) {
                // 阶段 1/2 等距排在底线 [exTray..exVolume]
                const float p0x = slotXs[i];
                const float p0y = baseY;
                // 最终落位在半径 kRingR 的圆周底部 105° 缺口（i=3 -> 58°, i=2 -> 79°, i=1 -> 101°, i=0 -> 122°）
                const float targetDeg = kOrbitDotDeg[3 - i];
                const float targetRad = targetDeg * PI / 180.0f;
                const float p2x = wifiX + kRingR * std::cos(targetRad);
                const float p2y = cy + kRingR * std::sin(targetRad);

                // 短弧扫过左下方（s3Raw ≈ 0.30）后右到左错峰启动
                const float orbStart = 0.30f + static_cast<float>(3 - i) * 0.055f;
                const float orbU = CubicBezierEase(std::clamp((s3Raw - orbStart) / (1.0f - orbStart), 0.0f, 1.0f),
                                                   0.22f, 1.0f, 0.36f, 1.0f);
                // 二阶贝塞尔弧线控制点（向下微弯，顺着左下方圆弧滑入轨道）
                const float p1x = (p0x + p2x) * 0.5f - 4.0f;
                const float p1y = std::max(p0y, p2y) + 9.0f;
                const float omt = 1.0f - orbU;
                const float dx = omt * omt * p0x + 2.0f * omt * orbU * p1x + orbU * orbU * p2x;
                const float dy = omt * omt * p0y + 2.0f * omt * orbU * p1y + orbU * orbU * p2y;
                const float dotR = lerp(2.0f, 1.45f, orbU);

                auto sh = shadowBrush(0.48f * dotA);
                auto br = strokeBrush(0.96f * dotA);
                if (sh) m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dx, dy + kShadowDy), dotR, dotR), sh.Get());
                if (br) m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dx, dy), dotR, dotR), br.Get());
            }
        }
    }

    // ---- 3. 右侧电池（🔋）三阶段形变：水平缩成 2.4×13 竖线 → 起势弯成 22° 短弧 → 逆时针绕行 615° 拉伸成 255° 开环 ----
    if (p < 0.28f) {
        // 阶段 1 (p ∈ [0.00, 0.28])：淡出填充/闪电/电极，外框水平平滑收缩为 2.4×13 圆头竖线
        const float fillFade = std::clamp(1.0f - p / 0.10f, 0.0f, 1.0f);
        const float e1 = CubicBezierEase(std::clamp((p - 0.03f) / 0.25f, 0.0f, 1.0f), 0.22f, 1.0f, 0.36f, 1.0f);
        const float bw = lerp(20.0f, 2.4f, e1);
        const float bh = lerp(10.0f, 13.0f, e1);
        const float brRad = lerp(2.8f, 1.2f, e1);
        const float batCx = exBattery - 1.0f * (1.0f - e1);
        const D2D1_RECT_F body = D2D1::RectF(batCx - bw * 0.5f, cy - bh * 0.5f,
                                             batCx + bw * 0.5f, cy + bh * 0.5f);
        auto sh = shadowBrush(0.45f);
        auto br = strokeBrush(lerp(0.84f, 0.96f, e1));
        if (bw <= 3.6f) {
            // 接近竖线时填充为实心圆头竖条（宽 2.4px、高 13px）
            if (sh) m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(body.left, body.top + kShadowDy, body.right, body.bottom + kShadowDy), brRad, brRad), sh.Get());
            if (br) m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(body, brRad, brRad), br.Get());
        } else {
            if (sh) m_d2dContext->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(body.left, body.top + kShadowDy, body.right, body.bottom + kShadowDy), brRad, brRad), sh.Get(), 1.15f);
            if (br) m_d2dContext->DrawRoundedRectangle(D2D1::RoundedRect(body, brRad, brRad), br.Get(), 1.15f);
        }

        // 右侧电极与内部真实电量条在 p ∈ [0.00, 0.10] 先柔和淡出
        if (fillFade > 0.01f) {
            const D2D1_RECT_F tip = D2D1::RectF(body.right + 1.0f, cy - 1.9f, body.right + 2.6f, cy + 1.9f);
            auto tb = strokeBrush(0.75f * fillFade);
            if (tb) m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(tip, 0.8f, 0.8f), tb.Get());

            SYSTEM_POWER_STATUS ps{};
            int pct = 85;
            bool charging = false;
            if (GetSystemPowerStatus(&ps) && ps.BatteryLifePercent != 255) {
                pct = std::clamp(static_cast<int>(ps.BatteryLifePercent), 0, 100);
                charging = (ps.ACLineStatus == 1) || ((ps.BatteryFlag & 8) != 0);
            }
            if (pct > 0 && bw > 9.0f) {
                const float inset = 2.05f;
                const float innerMaxW = std::max(0.0f, (body.right - body.left) - inset * 2.0f);
                const float innerH = std::max(2.0f, bh - inset * 2.0f);
                const float fillW = std::max(2.0f, innerMaxW * (static_cast<float>(pct) / 100.0f));
                ComPtr<ID2D1SolidColorBrush> fb;
                const D2D1_COLOR_F fc = charging
                    ? D2D1::ColorF(0.188f, 0.820f, 0.345f, 0.96f * fillFade)
                    : (pct <= 20 ? D2D1::ColorF(1.0f, 0.271f, 0.227f, 0.96f * fillFade)
                                 : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f * fillFade));
                if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(fc, &fb))) {
                    m_d2dContext->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(body.left + inset, cy - innerH * 0.5f,
                                                      body.left + inset + std::min(fillW, innerMaxW), cy + innerH * 0.5f),
                                          1.4f, 1.4f),
                        fb.Get());
                }
            }
            if (charging && m_duoLightningFormat) {
                const wchar_t bolt = L'\uE945';
                auto boltBr = strokeBrush(0.98f * fillFade);
                if (boltBr) m_d2dContext->DrawTextW(&bolt, 1, m_duoLightningFormat.Get(),
                    D2D1::RectF(batCx - 6.0f, cy - 6.0f, batCx + 6.0f, cy + 6.0f), boltBr.Get());
            }
        }
    } else if (p < 0.38f) {
        // 阶段 2 (p ∈ [0.28, 0.38])：竖线向右下轻沉 2px，并弯曲为贴合外环半径 R 的 22° 圆头短弧
        const float e2 = CubicBezierEase((p - 0.28f) / 0.10f, 0.22f, 1.0f, 0.36f, 1.0f);
        // 目标起点：以 wifiX 为圆心、半径 kRingR 在 4 点钟 (+30°) 处的 22° 短弧（+41° CCW 到 +19°）
        const float startCx = exBattery - kRingR * std::cos(30.0f * PI / 180.0f);
        const float arcCx = lerp(startCx + 2.0f * e2, wifiX, e2);
        const float arcCy = cy + 2.0f * (1.0f - std::fabs(e2 * 2.0f - 1.0f));
        const float spanDeg = lerp(6.0f, 22.0f, e2);
        const float strokeW = lerp(2.2f, 1.85f, e2);
        auto sh = shadowBrush(0.50f);
        auto br = strokeBrush(0.97f);
        if (sh) drawArcCcw(arcCx, arcCy + kShadowDy, kRingR, 30.0f + spanDeg * 0.5f, 30.0f - spanDeg * 0.5f, sh.Get(), strokeW);
        if (br) drawArcCcw(arcCx, arcCy, kRingR, 30.0f + spanDeg * 0.5f, 30.0f - spanDeg * 0.5f, br.Get(), strokeW);
    } else {
        // 阶段 3 (p ∈ [0.38, 1.00])：短弧绕实时 Wi-Fi 中心逆时针 CCW 绕行（4点→12点→9点→6点→3点→12点→7:30）
        // 前半段保持 22°~35° 短弧，扫过 8 点钟后平滑拉伸至 255°，定格在 4:30 (+37.5°) ~ 7:30 (-217.5°)，底留 105° 缺口
        const float headEase = CubicBezierEase(s3Raw, 0.22f, 1.0f, 0.36f, 1.0f);
        // 前导端：+19° 逆时针扫 596.5° 至 -577.5°（≡ +142.5°，即 7:30 位置）
        const float headDeg = lerp(19.0f, -577.5f, headEase);
        // 弧长：前半段（s3Raw <= 0.52）保持 22°~34°；扫过 8 点钟后（s3Raw > 0.52）平滑拉伸至 255°
        float spanDeg = 22.0f;
        if (s3Raw <= 0.52f) {
            spanDeg = lerp(22.0f, 34.0f, s3Raw / 0.52f);
        } else {
            const float stretch = CubicBezierEase((s3Raw - 0.52f) / 0.48f, 0.22f, 1.0f, 0.36f, 1.0f);
            spanDeg = lerp(34.0f, 255.0f, stretch);
        }
        const float tailDeg = headDeg + spanDeg; // tailDeg > headDeg，从 tailDeg 逆时针扫向 headDeg
        const float strokeW = lerp(1.85f, kArcStroke, s3Ease);
        auto sh = shadowBrush(0.55f);
        auto br = strokeBrush(0.98f);
        if (sh) drawArcCcw(wifiX, cy + kShadowDy, kRingR, tailDeg, headDeg, sh.Get(), strokeW);
        if (br) drawArcCcw(wifiX, cy, kRingR, tailDeg, headDeg, br.Get(), strokeW);
    }
}

void StatusBarModule::DrawBarItems() {
    if (!m_barMode || !m_d2dContext || m_barItems.empty()) {
        return;
    }
    using Microsoft::WRL::ComPtr;
    const float pillH = m_leftPillLocal.bottom - m_leftPillLocal.top;
    const float iconSize = m_barItemSizeDip;   // 唯一尺寸源
    // gap 已改为局部 kGap = 8.0f（见下方左岛排布）
    const float y = m_leftPillLocal.top + (pillH - iconSize) * 0.5f;

    // ===== 左岛：按岛中心反推起点，左右留白恒等、间距完全均匀 =====
    std::vector<int> leftIdx;
    std::vector<int> rightIdx;
    for (int i = 0; i < static_cast<int>(m_barItems.size()); ++i) {
        (m_barItems[i].onRightSide ? rightIdx : leftIdx).push_back(i);
    }
    if (m_itemHoverT.size() != m_barItems.size()) {
        m_itemHoverT.assign(m_barItems.size(), 0.0f);
    }

    constexpr float kPadX = 14.0f;
    constexpr float kGap = 8.0f;
    const int nLeft = static_cast<int>(leftIdx.size());
    const float contentW = static_cast<float>(nLeft) * iconSize
                         + static_cast<float>(std::max(0, nLeft - 1)) * kGap;
    float x = (m_leftPillLocal.left + m_leftPillLocal.right - contentW) * 0.5f;
    (void)kPadX;   // 宽度由 LeftIslandWidthDip 保证与 contentW + 2*padX 相等
    for (int i : leftIdx) {
        auto& item = m_barItems[i];
        item.rect = D2D1::RectF(x, y, x + iconSize, y + iconSize);
        x += iconSize + kGap;
    }

    // ===== 右岛：右边缘锚定，时钟位置固定不动 =====
    (void)0;   // clockW 已并入 m_clockPillLocal 宽度
    const float iconStep = 12.0f;
    (void)0;   // clockRight 已改用整岛矩形
    const float iconRight = m_clockPillLocal.left - 10.0f;
    const float iconY = m_rightPillLocal.top + (pillH - iconSize) * 0.5f;

    // 收起态只留一个电池位（最右），展开态按 12px 间距向左铺开
    // t 未使用：右岛绘制已全部交给 DrawTrayMorph
    float ix = iconRight;
    if (true) {
        for (int k = static_cast<int>(rightIdx.size()) - 1; k >= 0; --k) {
            const int i = rightIdx[k];
            auto& item = m_barItems[i];
            ix -= iconSize;
            item.rect = D2D1::RectF(ix, iconY, ix + iconSize, iconY + iconSize);
            ix -= iconStep;
        }
    }

    // ===== 绘制（拖拽中的图标留到最后置顶绘制，并彻底移除底部小白点/白杠）=====
    if (m_itemOffsetX.size() != m_barItems.size()) {
        m_itemOffsetX.assign(m_barItems.size(), 0.0f);
    }
    if (!m_badgeFormat && m_ctx && m_ctx->Graphics().DWriteFactory()) {
        m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            9.5f, L"zh-CN", &m_badgeFormat);
        if (m_badgeFormat) {
            m_badgeFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_badgeFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }

    const HWND fgHwnd = GetForegroundWindow();
    auto drawSingleLeftItem = [&](int i, bool isDragged) {
        auto& item = m_barItems[i];
        const D2D1_RECT_F& r = item.rect;
        const float w = r.right - r.left;
        if (w <= 0.5f || item.onRightSide) {
            return;
        }
        (void)w;

        const float ht = (!m_isDraggingBarItem && i < static_cast<int>(m_itemHoverT.size())) ? m_itemHoverT[i] : 0.0f;
        const bool isFlashing = (!item.isStart && item.trayGlyph == 0 && m_ctx && m_ctx->IsExeFlashing(item.exe));
        float flashLift = 0.0f;
        if (isFlashing) {
            const ULONGLONG fStart = m_ctx->FlashStartMs(item.exe);
            const float fSec = static_cast<float>(GetTickCount64() - fStart) * 0.001f;
            if (fSec < 0.9f) {
                flashLift = -3.8f * std::exp(-fSec * 3.6f) * std::fabs(std::sin(fSec * 12.5f));
            }
        }
        const float scale = isDragged ? 1.08f : (1.0f + 0.08f * ht);
        const float offsetX = isDragged ? 0.0f : m_itemOffsetX[i];
        const float cx = isDragged ? m_dragCursorX : ((r.left + r.right) * 0.5f + offsetX);
        const float cy = (r.top + r.bottom) * 0.5f + flashLift;
        const float half = 15.0f * scale;   // 图标本体 30 DIP
        const D2D1_RECT_F dr = D2D1::RectF(cx - half, cy - half, cx + half, cy + half);

        // 悬停/前台激活底色：严格 38x38、圆角 10、垂直居中于 52 DIP 胶囊内（上下各留 7 DIP 呼吸空隙）
        bool isActiveFg = false;
        for (HWND h : item.windows) {
            if (h && h == fgHwnd) {
                isActiveFg = true;
                break;
            }
        }
        if (m_lensPassSkipHoverIcon && !m_isDraggingBarItem && i == m_hoverItem) {
            return;
        }
        if (isDragged || isActiveFg || (!m_lensEffect.IsActive() && (ht > 0.01f || (!m_isDraggingBarItem && i == m_hoverItem)))) {
            ComPtr<ID2D1SolidColorBrush> hl;
            const float activeA = (isDragged || isActiveFg) ? 0.15f : 0.0f;
            const float hoverA = 0.13f * std::max(ht, (!m_isDraggingBarItem && i == m_hoverItem) ? 1.0f : 0.0f);
            const float a = std::max(activeA, hoverA);
            const float hHalf = 19.0f;
            const float pillMidY = (m_leftPillLocal.top + m_leftPillLocal.bottom) * 0.5f;
            const D2D1_ROUNDED_RECT tileRR = D2D1::RoundedRect(
                D2D1::RectF(cx - hHalf, pillMidY - hHalf, cx + hHalf, pillMidY + hHalf),
                10.0f, 10.0f);
            if (a > 0.005f && SUCCEEDED(m_d2dContext->CreateSolidColorBrush(
                    D2D1::ColorF(1.0f, 1.0f, 1.0f, a), &hl))) {
                m_d2dContext->FillRoundedRectangle(tileRR, hl.Get());
            }
            if (isActiveFg) {
                ComPtr<ID2D1SolidColorBrush> tileRim;
                if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(
                        D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f), &tileRim))) {
                    m_d2dContext->DrawRoundedRectangle(tileRR, tileRim.Get(), 0.75f);
                }
                // 前台激活窗口底部精致微光指示条（14x2.4 DIP）
                ComPtr<ID2D1SolidColorBrush> pillBr;
                if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(
                        D2D1::ColorF(0.62f, 0.85f, 1.0f, 0.92f), &pillBr))) {
                    const float indY = m_leftPillLocal.bottom - 3.6f;
                    m_d2dContext->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(cx - 7.0f, indY - 1.2f, cx + 7.0f, indY + 1.2f), 1.2f, 1.2f),
                        pillBr.Get());
                }
            }
        }

        if (item.isStart) {
            DrawBarStartGlyph(dr);
            return;
        }
        if (item.trayGlyph != 0) {
            DrawBarTrayGlyph(dr, item.trayGlyph);
            return;
        }
        if (isFlashing) {
            // 新消息高级呼吸提醒底托（绘制在图标下方，不被遮盖）：暖琥珀/珊瑚红柔和发光胶囊 + 顶部 1px 亮边
            const float phase = static_cast<float>(GetTickCount64() % 1800) / 1800.0f * 6.2831853f;
            const float breath = 0.62f + 0.38f * (0.5f + 0.5f * std::sin(phase));
            const float hHalf = 19.0f;
            const float pillMidY = (m_leftPillLocal.top + m_leftPillLocal.bottom) * 0.5f;
            const D2D1_RECT_F alertR = D2D1::RectF(cx - hHalf, pillMidY - hHalf, cx + hHalf, pillMidY + hHalf);
            D2D1_GRADIENT_STOP aStops[2]{
                { 0.0f, D2D1::ColorF(1.0f, 0.451f, 0.216f, 0.38f * breath) },
                { 1.0f, D2D1::ColorF(1.0f, 0.28f, 0.22f, 0.24f * breath) }
            };
            ComPtr<ID2D1GradientStopCollection> aCol;
            ComPtr<ID2D1LinearGradientBrush> aBr;
            if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(aStops, 2, &aCol)) &&
                SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(alertR.left, alertR.top), D2D1::Point2F(alertR.left, alertR.bottom)),
                    aCol.Get(), &aBr))) {
                m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(alertR, 10.0f, 10.0f), aBr.Get());
            }
            ComPtr<ID2D1SolidColorBrush> aRim;
            if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.686f, 0.431f, 0.58f * breath), &aRim))) {
                m_d2dContext->DrawRoundedRectangle(D2D1::RoundedRect(alertR, 10.0f, 10.0f), aRim.Get(), 1.0f);
            }
        }
        if (item.icon) {
            m_d2dContext->DrawBitmap(item.icon.Get(), dr, 1.0f,
                                     D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, nullptr);
        }

        // 图标下方醒目橙红发光指示条（切回该窗口立即清除）
        if (isFlashing) {
            const float phase = static_cast<float>(GetTickCount64() % 1800) / 1800.0f * 6.2831853f;
            const float breath = 0.62f + 0.38f * (0.5f + 0.5f * std::sin(phase));
            ComPtr<ID2D1SolidColorBrush> haloBr, coreBr;
            const float dotY = m_leftPillLocal.bottom - 5.0f;
            if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.52f, 0.22f, 0.50f * breath), &haloBr))) {
                m_d2dContext->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(cx - 9.5f, dotY - 2.6f, cx + 9.5f, dotY + 2.6f), 2.6f, 2.6f), haloBr.Get());
            }
            if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.42f, 0.26f, 1.0f), &coreBr))) {
                m_d2dContext->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(cx - 6.0f, dotY - 1.6f, cx + 6.0f, dotY + 1.6f), 1.6f, 1.6f), coreBr.Get());
            }
        }

        // 多窗口计数角标（仅 windowCount >= 2 时在右上角绘制直径 14 DIP 深色半透明微玻璃圆点 + 9.5 DIP 白字）
        const size_t winCount = item.windows.size();
        if (winCount >= 2 && m_badgeFormat) {
            const float bx = cx + 13.5f;
            const float by = cy - 12.5f;
            const float br = 7.0f;
            ComPtr<ID2D1SolidColorBrush> bgBr;
            if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(
                    D2D1::ColorF(0.07f, 0.09f, 0.13f, 0.82f), &bgBr))) {
                m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by), br, br), bgBr.Get());
            }
            ComPtr<ID2D1SolidColorBrush> rimBr;
            if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(
                    D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.34f), &rimBr))) {
                m_d2dContext->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by), br - 0.5f, br - 0.5f), rimBr.Get(), 1.0f);
            }
            ComPtr<ID2D1SolidColorBrush> txtBr;
            if (SUCCEEDED(m_d2dContext->CreateSolidColorBrush(
                    D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f), &txtBr))) {
                wchar_t numBuf[8]{};
                if (winCount > 9) {
                    wcscpy_s(numBuf, L"9+");
                } else {
                    swprintf_s(numBuf, L"%zu", winCount);
                }
                const D2D1_RECT_F tr = D2D1::RectF(bx - br, by - br, bx + br, by + br);
                m_d2dContext->DrawTextW(numBuf, static_cast<UINT32>(wcslen(numBuf)),
                                        m_badgeFormat.Get(), tr, txtBr.Get());
            }
        }
    };

    // 左岛内按钮与悬停底色严格裁切在外层胶囊几何内（保留 3.5 DIP 内边距），杜绝直角溢出
    ComPtr<ID2D1RoundedRectangleGeometry> leftClipGeo;
    ComPtr<ID2D1Layer> leftClipLayer;
    bool leftClipOn = false;
    {
        const float leftRad = std::min((m_leftPillLocal.bottom - m_leftPillLocal.top) * 0.5f, 26.0f);
        const D2D1_ROUNDED_RECT clipRR = D2D1::RoundedRect(
            D2D1::RectF(m_leftPillLocal.left + 3.5f, m_leftPillLocal.top + 3.5f,
                        m_leftPillLocal.right - 3.5f, m_leftPillLocal.bottom - 3.5f),
            std::max(leftRad - 3.5f, 6.0f), std::max(leftRad - 3.5f, 6.0f));
        if (SUCCEEDED(m_ctx->Graphics().D2DFactory()->CreateRoundedRectangleGeometry(clipRR, &leftClipGeo)) &&
            SUCCEEDED(m_d2dContext->CreateLayer(&leftClipLayer))) {
            m_d2dContext->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), leftClipGeo.Get()), leftClipLayer.Get());
            leftClipOn = true;
        }
    }

    for (int i = 0; i < static_cast<int>(m_barItems.size()); ++i) {
        if (m_isDraggingBarItem && i == m_dragItemIdx) {
            continue;
        }
        drawSingleLeftItem(i, false);
    }
    if (m_isDraggingBarItem && m_dragItemIdx >= 0 && m_dragItemIdx < static_cast<int>(m_barItems.size())) {
        drawSingleLeftItem(m_dragItemIdx, true);
    }

    if (leftClipOn) {
        m_d2dContext->PopLayer();
    }

    if (m_ctx && m_ctx->ConfigMgr().Config().unifiedBarMode) {
        DrawUnifiedSegments();
        // 融合底栏内原汁原味保留 Duo 三阶段展开/收起几何形变动画
        m_d2dContext->PushAxisAlignedClip(m_duoPillLocal, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        DrawTrayMorph(m_rightExpandT);
        m_d2dContext->PopAxisAlignedClip();
        m_d2dContext->PushAxisAlignedClip(m_clockPillLocal, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        DrawBarClock(pillH, pillH, 0.0f);
        m_d2dContext->PopAxisAlignedClip();
    } else {
        // 组合徽标 <-> 托盘列队的形变层，画在图标之上、时钟之下
        m_d2dContext->PushAxisAlignedClip(m_duoPillLocal, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        DrawTrayMorph(m_rightExpandT);
        m_d2dContext->PopAxisAlignedClip();
        m_d2dContext->PushAxisAlignedClip(m_clockPillLocal, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        DrawBarClock(pillH, pillH, 0.0f);
        m_d2dContext->PopAxisAlignedClip();
    }
}
void StatusBarModule::SyncAndRenderGlass(HWND trayHwnd) {
    if (!m_glassBgHwnd || !m_ctx || m_fullscreenHidden || (!trayHwnd && !m_barMode)) {
        return;
    }

    RECT trayRect{};
    const bool hasTrayRect = trayHwnd && GetWindowRect(trayHwnd, &trayRect) &&
                             (trayRect.left > -10000 && trayRect.top > -10000);
    if (!hasTrayRect || m_barMode) {
        // 原生任务栏已移出屏幕外（-32000）防闪现时，直接锚定主显示器底边
        HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hMon, &mi)) {
            m_monitorRect = mi.rcMonitor;
        }
        const int desiredH = static_cast<int>(std::lround(52.0f * m_dpiScale));
        const bool isUnified = m_ctx->ConfigMgr().Config().unifiedBarMode;
        const int bottomMargin = static_cast<int>(std::lround((isUnified ? 10.0f : 6.0f) * m_dpiScale));
        m_glassScreenRect = m_monitorRect;
        m_glassScreenRect.bottom = m_monitorRect.bottom - bottomMargin;
        m_glassScreenRect.top = m_glassScreenRect.bottom - desiredH;
    } else {
        ClearTaskbarBackdrop(trayHwnd);
        SetTaskbarAccentState(trayHwnd, 2 /*TRANSPARENTGRADIENT*/, 0x00000000);
        const int trayH = trayRect.bottom - trayRect.top;
        const int desiredH = static_cast<int>(std::lround(52.0f * m_dpiScale));   // 胶囊 52 DIP
        const int pillTopPx = trayRect.top + (trayH - desiredH) / 2;
        m_glassScreenRect = trayRect;
        m_glassScreenRect.top = pillTopPx;
        m_glassScreenRect.bottom = pillTopPx + desiredH;
    }

    const int pillW = m_glassScreenRect.right - m_glassScreenRect.left;
    const int pillH = m_glassScreenRect.bottom - m_glassScreenRect.top;
    if (pillW <= 20 || pillH <= 10) {
        return;
    }

    m_shadowPadPx = static_cast<int>(std::lround(13.0f * m_dpiScale));   // 52 + 13*2 = 78 DIP 窗口
    const int winX = m_glassScreenRect.left - m_shadowPadPx;
    const int winY = m_glassScreenRect.top - m_shadowPadPx;
    const int w = pillW + m_shadowPadPx * 2;
    const int h = pillH + m_shadowPadPx * 2;

    const bool boundsChanged = (w != m_bgW || h != m_bgH || winX != m_bgWinX || winY != m_bgWinY);
    bool needRecreate = (!m_swapChain || !m_d2dContext);
    bool sizeChanged = (w != m_bgW || h != m_bgH);
    m_bgW = w;
    m_bgH = h;
    m_bgWinX = winX;
    m_bgWinY = winY;

    // 仅在首次创建或几何变化时调整窗口位置与 Z 序，严禁 1 秒定时器无脑强刷 HWND_TOPMOST 抢占截图浮层
    if (needRecreate || boundsChanged || !m_firstFrameReady) {
        SetWindowPos(
            m_glassBgHwnd,
            m_barMode ? HWND_TOPMOST : trayHwnd,
            winX,
            winY,
            m_bgW,
            m_bgH,
            SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        if (m_duoHitHwnd && m_barMode && !m_fullscreenHidden) {
            SetWindowPos(m_duoHitHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
    }

    if (needRecreate) {
        if (!CreateRenderResources()) {
            return;
        }
    } else if (sizeChanged) {
        ReleaseLensTargets();
        m_d2dContext->SetTarget(nullptr);
        m_swapChainRTV.Reset();
        m_targetBitmap.Reset();
        m_swapChain->ResizeBuffers(2, static_cast<UINT>(m_bgW), static_cast<UINT>(m_bgH),
                                   DXGI_FORMAT_B8G8R8A8_UNORM, 0);
        BindBackBuffer();
    }

    RenderBarFrame();
    // 首帧数据真正提交呈现后再显示窗口，杜绝启动阶段出现空白胶囊卡在屏幕底部
    if (!m_firstFrameReady && !m_fullscreenHidden) {
        m_firstFrameReady = true;
        ShowWindow(m_glassBgHwnd, SW_SHOWNOACTIVATE);
        if (m_duoHitHwnd && m_barMode) {
            ShowWindow(m_duoHitHwnd, SW_SHOWNOACTIVATE);
        }
    }
}

void StatusBarModule::DrawForegroundHoveredIcon() {
    if (m_isDraggingBarItem || m_hoverItem < 0 || m_hoverItem >= static_cast<int>(m_barItems.size())) {
        return;
    }
    const auto& item = m_barItems[static_cast<size_t>(m_hoverItem)];
    if (item.onRightSide || item.rect.right <= item.rect.left) {
        return;
    }
    const float cx = (item.rect.left + item.rect.right) * 0.5f;
    const float cy = (item.rect.top + item.rect.bottom) * 0.5f;
    // 清晰锐利 1.06x 前景图标叠绘在液态玻璃透镜最上层
    const float half = 15.0f * 1.06f;
    const D2D1_RECT_F dr = D2D1::RectF(cx - half, cy - half, cx + half, cy + half);
    if (item.isStart) {
        DrawBarStartGlyph(dr);
    } else if (item.trayGlyph != 0) {
        DrawBarTrayGlyph(dr, item.trayGlyph);
    } else if (item.icon) {
        m_d2dContext->DrawBitmap(item.icon.Get(), dr, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, nullptr);
    }
}

void StatusBarModule::RenderBarFrame() {
    if (!m_glassBgHwnd || !m_ctx || m_fullscreenHidden || !m_d2dContext || !m_swapChain || m_bgW <= 0 || m_bgH <= 0) {
        return;
    }

    const int pillW = m_glassScreenRect.right - m_glassScreenRect.left;
    const int pillH = m_glassScreenRect.bottom - m_glassScreenRect.top;
    if (pillW <= 20 || pillH <= 10) {
        return;
    }

    const float padDip = static_cast<float>(m_shadowPadPx) / m_dpiScale;
    const float pillWDip = static_cast<float>(pillW) / m_dpiScale;
    const float pillHDip = static_cast<float>(pillH) / m_dpiScale;

    const bool isUnified = m_ctx->ConfigMgr().Config().unifiedBarMode;
    const float pillTopD = padDip;
    const float pillBotD = padDip + pillHDip;
    const float leftW = LeftIslandWidthDip();

    if (isUnified) {
        // ===== Lucent 风格单条融合悬浮胶囊布局（内嵌动态展开/收起 Duo 引擎 + 窄屏/多应用自适应收缩）=====
        const float duoSlotsW = m_duoW;
        const float clockW = 78.0f;
        const float maxTotalW = std::max(320.0f, pillWDip - 24.0f);
        // 优先保障：应用区 + Duo 动态区 + 时钟永不被裁切；空间紧张时平滑收窄或隐藏搜索/媒体胶囊
        const float baseCoreW = leftW + duoSlotsW + clockW + 24.0f;
        const float extraAvail = std::max(0.0f, maxTotalW - baseCoreW);

        float searchW = 0.0f;
        float mediaW = 0.0f;
        if (extraAvail >= 148.0f + 190.0f + 16.0f) {
            searchW = 148.0f;
            mediaW = 190.0f;
        } else if (extraAvail >= 92.0f + 128.0f + 16.0f) {
            const float usable = extraAvail - 16.0f;
            searchW = std::clamp(usable * 0.42f, 92.0f, 148.0f);
            mediaW = std::clamp(usable - searchW, 128.0f, 190.0f);
        } else if (extraAvail >= 120.0f + 8.0f) {
            mediaW = std::min(190.0f, extraAvail - 8.0f);
        } else if (extraAvail >= 84.0f + 8.0f) {
            searchW = std::min(148.0f, extraAvail - 8.0f);
        }

        const float extrasW = (searchW > 0.0f ? (8.0f + searchW) : 0.0f)
                            + (mediaW > 0.0f ? (8.0f + mediaW) : 0.0f);
        const float totalW = std::min(maxTotalW, leftW + extrasW + 8.0f + duoSlotsW + 6.0f + clockW + 10.0f);
        const float startX = padDip + (pillWDip - totalW) * 0.5f;

        m_unifiedPillLocal = D2D1::RectF(startX, pillTopD, startX + totalW, pillBotD);
        m_leftPillLocal    = D2D1::RectF(startX, pillTopD, startX + leftW, pillBotD);

        float curX = m_leftPillLocal.right;
        const float midY = (pillTopD + pillBotD) * 0.5f;
        if (searchW > 0.0f) {
            curX += 8.0f;
            m_searchPillLocal = D2D1::RectF(curX, midY - 17.0f, curX + searchW, midY + 17.0f);
            curX = m_searchPillLocal.right;
        } else {
            m_searchPillLocal = D2D1::RectF(0, 0, 0, 0);
        }

        if (mediaW > 0.0f) {
            curX += 8.0f;
            m_mediaPillLocal = D2D1::RectF(curX, midY - 18.0f, curX + mediaW, midY + 18.0f);
            const float btnR = m_mediaPillLocal.right - 7.0f;
            m_mediaNextLocal = D2D1::RectF(btnR - 20.0f, midY - 11.0f, btnR, midY + 11.0f);
            m_mediaPlayLocal = D2D1::RectF(m_mediaNextLocal.left - 24.0f, midY - 12.0f, m_mediaNextLocal.left - 2.0f, midY + 12.0f);
            m_mediaPrevLocal = D2D1::RectF(m_mediaPlayLocal.left - 22.0f, midY - 11.0f, m_mediaPlayLocal.left - 2.0f, midY + 11.0f);
            curX = m_mediaPillLocal.right;
        } else {
            m_mediaPillLocal = D2D1::RectF(0, 0, 0, 0);
            m_mediaPrevLocal = D2D1::RectF(0, 0, 0, 0);
            m_mediaPlayLocal = D2D1::RectF(0, 0, 0, 0);
            m_mediaNextLocal = D2D1::RectF(0, 0, 0, 0);
        }

        const float duoL = curX + 8.0f;
        m_duoPillLocal     = D2D1::RectF(duoL, pillTopD, duoL + duoSlotsW, pillBotD);
        m_clockPillLocal   = D2D1::RectF(m_duoPillLocal.right + 6.0f, pillTopD, m_unifiedPillLocal.right - 8.0f, pillBotD);
        m_rightPillLocal   = m_clockPillLocal;
        m_volumePillLocal  = D2D1::RectF(0, 0, 0, 0);
        m_trayChevronLocal = D2D1::RectF(0, 0, 0, 0);

        // 融合模式下同步启用 m_duoHitHwnd 覆盖 Duo 区域：原汁原味 0ms 点击响应 + 自动悬停展开/收起
        if (m_duoHitHwnd) {
            const int hx = m_bgWinX + static_cast<int>(std::lround(m_duoPillLocal.left * m_dpiScale));
            const int hy = m_bgWinY + static_cast<int>(std::lround(m_duoPillLocal.top * m_dpiScale));
            const int hw = std::max(1, static_cast<int>(std::lround((m_duoPillLocal.right - m_duoPillLocal.left) * m_dpiScale)));
            const int hh = std::max(1, static_cast<int>(std::lround((m_duoPillLocal.bottom - m_duoPillLocal.top) * m_dpiScale)));
            if (hx != m_lastDuoHitX || hy != m_lastDuoHitY || hw != m_lastDuoHitW || hh != m_lastDuoHitH || !IsWindowVisible(m_duoHitHwnd)) {
                m_lastDuoHitX = hx;
                m_lastDuoHitY = hy;
                m_lastDuoHitW = hw;
                m_lastDuoHitH = hh;
                SetWindowPos(m_duoHitHwnd, HWND_TOPMOST, hx, hy, hw, hh, SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
        }
    } else {
        // ===== 三岛分离布局：左岛 + 10 DIP + Duo 中岛 + 10 DIP + 时钟右岛 =====
        const float gapBetween = 10.0f;
        const float duoW = m_duoW;
        const float clockW = 84.0f;
        const float totalW = leftW + gapBetween + duoW + gapBetween + clockW;
        const float startX = padDip + (pillWDip - totalW) * 0.5f;

        m_leftPillLocal  = D2D1::RectF(startX, pillTopD, startX + leftW, pillBotD);
        const float duoX = startX + leftW + gapBetween;
        m_duoPillLocal   = D2D1::RectF(duoX, pillTopD, duoX + duoW, pillBotD);
        const float clockX = duoX + duoW + gapBetween;
        m_clockPillLocal = D2D1::RectF(clockX, pillTopD, clockX + clockW, pillBotD);
        m_rightPillLocal = m_clockPillLocal;
        m_unifiedPillLocal = D2D1::RectF(0, 0, 0, 0);

        if (m_duoHitHwnd) {
            const int hx = m_bgWinX + static_cast<int>(std::lround(m_duoPillLocal.left * m_dpiScale));
            const int hy = m_bgWinY + static_cast<int>(std::lround(m_duoPillLocal.top * m_dpiScale));
            const int hw = std::max(1, static_cast<int>(std::lround((m_duoPillLocal.right - m_duoPillLocal.left) * m_dpiScale)));
            const int hh = std::max(1, static_cast<int>(std::lround((m_duoPillLocal.bottom - m_duoPillLocal.top) * m_dpiScale)));
            if (hx != m_lastDuoHitX || hy != m_lastDuoHitY || hw != m_lastDuoHitW || hh != m_lastDuoHitH) {
                m_lastDuoHitX = hx;
                m_lastDuoHitY = hy;
                m_lastDuoHitW = hw;
                m_lastDuoHitH = hh;
                SetWindowPos(m_duoHitHwnd, HWND_TOPMOST, hx, hy, hw, hh, SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
        }
    }
    m_ctx->ApplyCaptureAffinity(m_glassBgHwnd);
    SyncBarHitWindow();

    m_rightPillScreen.left = m_bgWinX + static_cast<LONG>(std::lround(m_rightPillLocal.left * m_dpiScale));
    m_rightPillScreen.top = m_bgWinY + static_cast<LONG>(std::lround(m_rightPillLocal.top * m_dpiScale));
    m_rightPillScreen.right = m_bgWinX + static_cast<LONG>(std::lround(m_rightPillLocal.right * m_dpiScale));
    m_rightPillScreen.bottom = m_bgWinY + static_cast<LONG>(std::lround(m_rightPillLocal.bottom * m_dpiScale));

    const float rad = std::min(pillHDip * 0.5f, 26.0f);   // 胶囊圆角 26 DIP

    ID3D11Device* d3dDev = m_ctx->Graphics().D3DDevice();
    ID3D11DeviceContext* d3dCtx = m_ctx->Graphics().D3DContext();
    const bool hasGpuBackdrop = d3dDev && d3dCtx && EnsureLensTargets(static_cast<UINT>(m_bgW), static_cast<UINT>(m_bgH));
    if (hasGpuBackdrop) {
        // 节流至 ~30fps 更新局部 RawBackdropTex + Dual-Kawase 模糊底图，前景悬停/透镜仍保持 120-240Hz 零掉帧
        const ULONGLONG nowMs = GetTickCount64();
        const bool needBackdrop = (m_lastBackdropUpdateMs == 0) ||
                                  (nowMs - m_lastBackdropUpdateMs >= 33) ||
                                  !m_backdropCapture.RawBackdropSRV();
        if (needBackdrop) {
            m_lastBackdropUpdateMs = nowMs;
            const RECT barScreen{ m_bgWinX, m_bgWinY, m_bgWinX + m_bgW, m_bgWinY + m_bgH };
            m_backdropCapture.Update(
                d3dDev, d3dCtx,
                m_ctx->Graphics().RawWallpaperTexture(),
                m_monitorRect, barScreen,
                static_cast<UINT>(m_bgW), static_cast<UINT>(m_bgH));
            if (m_backdropCapture.RawBackdropSRV() && m_blurredBackdropRTV) {
                m_lensEffect.RunDualKawaseBlur(
                    d3dCtx, m_backdropCapture.RawBackdropSRV(),
                    m_blurredBackdropRTV.Get(),
                    static_cast<UINT>(m_bgW), static_cast<UINT>(m_bgH));
            }
        }
    }

    const bool useLensPipeline = m_lensEffect.IsActive() && hasGpuBackdrop && m_swapChainRTV;

    HRESULT hr = S_OK;
    if (useLensPipeline) {
        // Pass 1b: 渲染磨砂底座层与全部未选中态图标到 BaseBarTex (m_baseBarD2dBmp)
        m_lensPassSkipHoverIcon = (m_hoverItem >= 0 && !m_isDraggingBarItem);
        m_d2dContext->SetTarget(m_baseBarD2dBmp.Get());
        m_d2dContext->BeginDraw();
        m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
        m_d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

        if (isUnified) {
            DrawIslandGlass(m_unifiedPillLocal, rad, 1.0f);
        } else {
            DrawIslandGlass(m_leftPillLocal, rad, 1.0f);
            DrawIslandGlass(m_duoPillLocal, rad, 1.0f);
            DrawIslandGlass(m_clockPillLocal, rad, 1.0f);
        }
        DrawBarItems();
        hr = m_d2dContext->EndDraw();
        m_lensPassSkipHoverIcon = false;
        m_d2dContext->SetTarget(m_targetBitmap.Get());

        if (SUCCEEDED(hr) && m_backdropCapture.RawBackdropSRV() && m_baseBarSRV) {
            // 确定当前透镜对应的底座胶囊 SDF
            const bool onDuo = (!isUnified && m_hoverItem < 0 && m_duoTargetExpanded && m_duoHoverSlot >= 0);
            const D2D1_RECT_F activePill = isUnified ? m_unifiedPillLocal : (onDuo ? m_duoPillLocal : m_leftPillLocal);
            m_lensEffect.SetTargetSize(static_cast<UINT>(m_bgW), static_cast<UINT>(m_bgH));
            m_lensEffect.SetBaseCapsule(
                ((activePill.left + activePill.right) * 0.5f) * m_dpiScale,
                ((activePill.top + activePill.bottom) * 0.5f) * m_dpiScale,
                ((activePill.right - activePill.left) * 0.5f) * m_dpiScale,
                ((activePill.bottom - activePill.top) * 0.5f) * m_dpiScale,
                rad * m_dpiScale,
                m_dpiScale);

            // Pass 2a: LiquidGlass 2.0 电影级光学折射 HLSL 渲染到 SwapChain BackBuffer
            m_lensEffect.Render(
                d3dCtx,
                m_backdropCapture.RawBackdropSRV(),
                m_baseBarSRV.Get(),
                m_swapChainRTV.Get());

            // Pass 2b: 将当前悬停选中的前景图标以 1.06x 清晰锐利地叠绘在透镜最上层
            if (m_hoverItem >= 0 && !m_isDraggingBarItem) {
                m_d2dContext->SetTarget(m_targetBitmap.Get());
                m_d2dContext->BeginDraw();
                m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
                DrawForegroundHoveredIcon();
                hr = m_d2dContext->EndDraw();
            }
        }
    } else {
        m_d2dContext->SetTarget(m_targetBitmap.Get());
        m_d2dContext->BeginDraw();
        m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
        m_d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

        if (isUnified) {
            DrawIslandGlass(m_unifiedPillLocal, rad, 1.0f);
        } else {
            DrawIslandGlass(m_leftPillLocal, rad, 1.0f);
            DrawIslandGlass(m_duoPillLocal, rad, 1.0f);
            DrawIslandGlass(m_clockPillLocal, rad, 1.0f);
        }

        DrawBarItems();
        hr = m_d2dContext->EndDraw();
    }

    if (SUCCEEDED(hr)) {
        hr = m_swapChain->Present(0, 0);
        if (SUCCEEDED(hr)) {
            if (IDCompositionDesktopDevice* dcomp = m_ctx->Graphics().DCompDevice()) {
                dcomp->Commit();
            }
            return;
        }
    }
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == D2DERR_RECREATE_TARGET) {
        m_ctx->HandleDeviceLost();
    }
}

LRESULT CALLBACK StatusBarModule::BarHitWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    StatusBarModule* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<StatusBarModule*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self) {
            self->m_barHitHwnd = hwnd;
        }
    } else {
        self = reinterpret_cast<StatusBarModule*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        auto remapMouseLParam = [&](LPARAM lp) -> LPARAM {
            if (!self->m_glassBgHwnd) return lp;
            POINT sp{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ClientToScreen(hwnd, &sp);
            ScreenToClient(self->m_glassBgHwnd, &sp);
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
            ClickAuditLog::Instance().Log("HIT", "StatusBarHit WM_LBUTTONDOWN pt=(%d,%d) cap=0x%p",
                                          GET_X_LPARAM(mapped), GET_Y_LPARAM(mapped), static_cast<void*>(GetCapture()));
            return self->HandleGlassBgMessage(msg, wParam, mapped);
        }
        case WM_RBUTTONUP: {
            const LPARAM mapped = remapMouseLParam(lParam);
            ClickAuditLog::Instance().Log("HIT", "StatusBarHit WM_RBUTTONUP pt=(%d,%d)",
                                          GET_X_LPARAM(mapped), GET_Y_LPARAM(mapped));
            return self->HandleGlassBgMessage(msg, wParam, mapped);
        }
        case WM_MOUSEMOVE:
        case WM_LBUTTONUP:
        case WM_RBUTTONDOWN:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
            return self->HandleGlassBgMessage(msg, wParam, remapMouseLParam(lParam));
        case WM_CONTEXTMENU:
        case WM_MOUSELEAVE:
        case WM_MOUSEWHEEL:
        case WM_CANCELMODE:
        case WM_KILLFOCUS:
        case WM_CAPTURECHANGED:
            return self->HandleGlassBgMessage(msg, wParam, lParam);
        default:
            break;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void StatusBarModule::SyncBarHitWindow(bool force) {
    if (!m_barHitHwnd) {
        return;
    }
    if (!m_barMode || m_fullscreenHidden || m_bgW <= 0 || m_bgH <= 0) {
        if (IsWindowVisible(m_barHitHwnd)) {
            ShowWindow(m_barHitHwnd, SW_HIDE);
        }
        return;
    }

    auto toPxRect = [&](const D2D1_RECT_F& r) -> RECT {
        return RECT{
            static_cast<LONG>(std::floor(r.left * m_dpiScale)),
            static_cast<LONG>(std::floor(r.top * m_dpiScale)),
            static_cast<LONG>(std::ceil(r.right * m_dpiScale)),
            static_cast<LONG>(std::ceil(r.bottom * m_dpiScale))
        };
    };
    const bool isUnified = m_ctx && m_ctx->ConfigMgr().Config().unifiedBarMode;
    const RECT lp = isUnified ? toPxRect(m_unifiedPillLocal) : toPxRect(m_leftPillLocal);
    const RECT dp = isUnified ? RECT{ 0, 0, 0, 0 } : toPxRect(m_duoPillLocal);
    const RECT cp = isUnified ? RECT{ 0, 0, 0, 0 } : toPxRect(m_clockPillLocal);

    auto eqRect = [](const RECT& a, const RECT& b) {
        return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
    };

    const bool posChanged = force ||
        (m_bgWinX != m_lastBarHitX || m_bgWinY != m_lastBarHitY || m_bgW != m_lastBarHitW || m_bgH != m_lastBarHitH);
    const bool rgnChanged = force ||
        !eqRect(lp, m_lastLeftPillPx) || !eqRect(dp, m_lastDuoPillPx) || !eqRect(cp, m_lastClockPillPx);

    if (!posChanged && !rgnChanged) {
        return;
    }

    if (posChanged) {
        m_lastBarHitX = m_bgWinX;
        m_lastBarHitY = m_bgWinY;
        m_lastBarHitW = m_bgW;
        m_lastBarHitH = m_bgH;
        // 仅同步几何与可见性，使用 SWP_NOZORDER 绝不抢占预览小窗或中岛浮窗的顶层 Z 序
        SetWindowPos(m_barHitHwnd, nullptr, m_bgWinX, m_bgWinY, m_bgW, m_bgH,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
    }

    if (rgnChanged) {
        m_lastLeftPillPx = lp;
        m_lastDuoPillPx = dp;
        m_lastClockPillPx = cp;

        const int radPx = std::max(1, static_cast<int>(std::lround(26.0f * m_dpiScale)));
        HRGN combined = CreateRectRgn(0, 0, 0, 0);
        auto addPill = [&](const RECT& pr) {
            if (pr.right > pr.left && pr.bottom > pr.top) {
                HRGN r = CreateRoundRectRgn(pr.left, pr.top, pr.right + 1, pr.bottom + 1, radPx * 2, radPx * 2);
                if (r) {
                    CombineRgn(combined, combined, r, RGN_OR);
                    DeleteObject(r);
                }
            }
        };
        addPill(lp);
        addPill(dp);
        addPill(cp);
        if (combined) {
            if (!SetWindowRgn(m_barHitHwnd, combined, TRUE)) {
                DeleteObject(combined);
            }
        }
        if (m_glassBgHwnd && !(m_ctx && m_ctx->ActiveScreenshotOverlay() != nullptr)) {
            if (!IsWindowVisible(m_glassBgHwnd)) {
                ShowWindow(m_glassBgHwnd, SW_SHOWNOACTIVATE);
            }
            SetWindowPos(m_glassBgHwnd, m_barHitHwnd, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
        static bool s_loggedActive = false;
        if (!s_loggedActive && IsWindowVisible(m_barHitHwnd)) {
            s_loggedActive = true;
            ClickAuditLog::Instance().LogWindowState("StatusBarRender_Live", m_glassBgHwnd);
            ClickAuditLog::Instance().LogWindowState("StatusBarHit_Live", m_barHitHwnd);
        }
    }
}

LRESULT StatusBarModule::HandleGlassBgMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    if (m_msgTaskbarCreated != 0 && msg == m_msgTaskbarCreated) {
        // explorer.exe 重启后自动重新挂载 TaskbarTap.dll，保持托盘与消息提醒不断联
        m_tapAttached = false;
        m_tapExplorerPid = 0;
        if (m_enabled && !m_fullscreenHidden) {
            ApplyToSystemTaskbars();
        }
        return 0;
    }
    if (msg == kMsgFullscreenWinSummon) {
        if (m_enabled && (m_fullscreenHidden || m_fullscreenWinPinned)) {
            m_fullscreenWinPinned = true;
            m_fullscreenHidden = false;
            m_pendingFullscreenHide = false;
            if (m_glassBgHwnd) {
                ShowWindow(m_glassBgHwnd, SW_SHOWNOACTIVATE);
                SetWindowPos(m_glassBgHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
            if (m_duoHitHwnd) {
                ShowWindow(m_duoHitHwnd, SW_SHOWNOACTIVATE);
                SetWindowPos(m_duoHitHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
            RenderBarFrame();
            UpdateFullscreenHooks();
        }
        return 0;
    }
    if (msg == kMsgFullscreenWinDismiss) {
        if (m_fullscreenWinPinned) {
            m_fullscreenWinPinned = false;
            UpdateFullscreenHooks();
            if (m_ctx && m_ctx->IsFullscreen()) {
                OnFullscreenChanged(true);
            }
        }
        return 0;
    }
    if (msg == kMsgCloseDuoPopup) {
        HideDuoQuickPopup();
        return 0;
    }
    if (msg == kMsgAppBarNotify) {
        if (wParam == ABN_POSCHANGED && m_barMode) {
            RegisterAppBar();
        } else if (wParam == ABN_FULLSCREENAPP) {
            const bool entering = (lParam != 0);
            if (entering) {
                // 沿用截图防误判：排除分层/工具覆盖层，绝不因截图遮罩触发隐藏
                HWND fg = GetForegroundWindow();
                const LONG_PTR ex = fg ? GetWindowLongPtrW(fg, GWL_EXSTYLE) : 0;
                if (fg && (ex & (WS_EX_LAYERED | WS_EX_TOOLWINDOW)) == 0) {
                    OnFullscreenChanged(true);
                }
            } else {
                OnFullscreenChanged(false);
            }
        }
        return 0;
    }
    if (msg == kMsgAudioChanged) {
        m_audio.SyncFromEndpoint();
        m_barDirty = true;
        if (m_duoPopupHwnd && m_duoPopupMode == 1) {
            RenderDuoQuickPopup();
        }
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
        return 0;
    }
    if (msg == kMsgBrightnessChanged) {
        if (m_duoPopupHwnd && m_duoPopupMode == 1) {
            RenderDuoQuickPopup();
        }
        m_barDirty = true;
        if (m_ctx) {
            m_ctx->RequestFrame();
        }
        return 0;
    }
    if (msg == WM_LBUTTONDOWN) {
        const float mxDip = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        const float myDip = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        if (PointInDuoIsland(mxDip, myDip)) {
            HandleDuoSlotClick(mxDip - m_duoPillLocal.left);
            return 0;
        }
        if (m_duoTargetExpanded) {
            StartDuoAnimation(false);
        }
        if (m_barMode) {
            m_barDragCommitted = false;
            m_dragDownX = mxDip;
            m_dragDownY = myDip;
            const int hit = HitTestBarItem(mxDip, myDip);
            // 索引 0 为开始按钮，锁定不可拖动
            if (hit > 0 && hit < static_cast<int>(m_barItems.size()) &&
                !m_barItems[hit].isStart && !m_barItems[hit].onRightSide) {
                m_dragItemIdx = hit;
                m_dragCursorX = mxDip;
                m_isDraggingBarItem = false;
                // 普通点击绝不调用 SetCapture，仅确认进入拖拽后再按需捕获，彻底消除泄露
                return 0;
            }
        }
    }
    if (msg == WM_QUERYENDSESSION || msg == WM_ENDSESSION) {
        // 关机/注销/崩溃兜底：先释放 AppBar 工作区，再把原生任务栏放回来
        UnregisterAppBar();
        if (HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
            ShowWindow(tray, SW_SHOW);
            SetWindowPos(tray, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            SetWindowPos(tray, HWND_NOTOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        return 0;
    }
    if (msg == WM_ACTIVATE) {
        if (LOWORD(wParam) == WA_INACTIVE && m_duoTargetExpanded &&
            !IsAnyDuoFlyoutOpen() && m_duoPopupDragSlider == 0) {
            StartDuoAnimation(false);
        }
    }
    if (msg == WM_NCHITTEST) {
        // 纯渲染窗永远穿透，三岛交互全部由上层 m_barHitHwnd / m_duoHitHwnd 接收
        return HTTRANSPARENT;
    }
    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }
    if (m_barMode) {
        switch (msg) {
        case WM_MOUSEMOVE: {
            const float dpi = m_dpiScale > 0.0f ? m_dpiScale : 1.0f;
            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / dpi;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / dpi;

            // 左岛拖拽排序逻辑（保护索引 0 开始按钮，任意方向移动 >= 5 DIP 锁定 m_barDragCommitted，松手绝不打开应用）
            if (m_dragItemIdx > 0 && (wParam & MK_LBUTTON) != 0) {
                const float ddx = dipX - m_dragDownX;
                const float ddy = dipY - m_dragDownY;
                if (!m_isDraggingBarItem && (ddx * ddx + ddy * ddy >= 25.0f)) {
                    m_isDraggingBarItem = true;
                    m_barDragCommitted = true;
                    KillTimer(m_glassBgHwnd, kTimerPreviewShow);
                    HidePreviewWindow();
                    SetCapture(m_barHitHwnd ? m_barHitHwnd : m_glassBgHwnd);
                }
                if (m_isDraggingBarItem && m_dragItemIdx < static_cast<int>(m_barItems.size())) {
                    m_dragCursorX = std::clamp(dipX, m_leftPillLocal.left + 54.0f, m_leftPillLocal.right - 20.0f);
                    const float slotPitch = m_barItemSizeDip + 8.0f;
                    // while 连续跨槽交换（严格禁止越过索引 0 的开始按钮）
                    while (m_dragItemIdx > 1 && !m_barItems[m_dragItemIdx - 1].isStart && !m_barItems[m_dragItemIdx - 1].onRightSide) {
                        const float leftCx = (m_barItems[m_dragItemIdx - 1].rect.left + m_barItems[m_dragItemIdx - 1].rect.right) * 0.5f;
                        if (m_dragCursorX < leftCx) {
                            std::swap(m_barItems[m_dragItemIdx], m_barItems[m_dragItemIdx - 1]);
                            if (m_itemOffsetX.size() == m_barItems.size()) {
                                m_itemOffsetX[m_dragItemIdx] = -slotPitch;
                            }
                            --m_dragItemIdx;
                        } else {
                            break;
                        }
                    }
                    while (m_dragItemIdx + 1 < static_cast<int>(m_barItems.size()) && !m_barItems[m_dragItemIdx + 1].onRightSide) {
                        const float rightCx = (m_barItems[m_dragItemIdx + 1].rect.left + m_barItems[m_dragItemIdx + 1].rect.right) * 0.5f;
                        if (m_dragCursorX > rightCx) {
                            std::swap(m_barItems[m_dragItemIdx], m_barItems[m_dragItemIdx + 1]);
                            if (m_itemOffsetX.size() == m_barItems.size()) {
                                m_itemOffsetX[m_dragItemIdx] = slotPitch;
                            }
                            ++m_dragItemIdx;
                        } else {
                            break;
                        }
                    }
                    m_barDirty = true;
                    if (m_ctx) {
                        m_ctx->RequestFrame();
                    }
                    return 0;
                }
            }

            const int hit = HitTestBarItem(dipX, dipY);
            if (m_ctx && m_ctx->ConfigMgr().Config().unifiedBarMode) {
                auto ptIn = [](const D2D1_RECT_F& r, float x, float y) {
                    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
                };
                int nextZone = 0;
                int nextDuoSlot = -1;
                if (ptIn(m_searchPillLocal, dipX, dipY)) nextZone = 1;
                else if (ptIn(m_mediaPrevLocal, dipX, dipY)) nextZone = 2;
                else if (ptIn(m_mediaPlayLocal, dipX, dipY)) nextZone = 3;
                else if (ptIn(m_mediaNextLocal, dipX, dipY)) nextZone = 4;
                else if (ptIn(m_duoPillLocal, dipX, dipY)) {
                    const float duoW = std::max(1.0f, m_duoPillLocal.right - m_duoPillLocal.left);
                    nextDuoSlot = std::clamp(static_cast<int>((dipX - m_duoPillLocal.left) / (duoW / 6.0f)), 0, 5);
                } else if (ptIn(m_clockPillLocal, dipX, dipY)) nextZone = 7;
                if (nextZone != m_unifiedHoverZone || nextDuoSlot != m_duoHoverSlot) {
                    m_unifiedHoverZone = nextZone;
                    m_duoHoverSlot = nextDuoSlot;
                    m_barDirty = true;
                    m_ctx->RequestFrame();
                }
            }
            if (hit != m_hoverItem) {
                m_hoverItem = hit;
                m_barDirty = true;
                if (m_ctx) {
                    m_ctx->RequestFrame();
                }
                // 交由全局单例 WindowPreviewPopup 处理 120ms 弹出 / 60ms 切换防抖与 250ms 跨隙宽容
                KillTimer(m_glassBgHwnd, kTimerPreviewShow);
                KillTimer(m_glassBgHwnd, kTimerPreviewHide);
                if (hit > 0 && hit < static_cast<int>(m_barItems.size()) &&
                    !m_barItems[hit].onRightSide && !m_barItems[hit].windows.empty()) {
                    m_pendingPreviewIdx = hit;
                    ShowPreviewForItem(hit);
                } else {
                    m_pendingPreviewIdx = -1;
                    if (m_ctx) {
                        m_ctx->Preview().RequestHideDelayed(this, 250);
                    }
                }
            }
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = m_barHitHwnd ? m_barHitHwnd : m_glassBgHwnd;
            TrackMouseEvent(&tme);
            return 0;
        }
        case WM_MOUSELEAVE:
            if (m_hoverItem != -1 || m_unifiedHoverZone != 0 || m_duoHoverSlot != -1) {
                m_hoverItem = -1;
                m_unifiedHoverZone = 0;
                m_duoHoverSlot = -1;
                m_barDirty = true;
            }
            KillTimer(m_glassBgHwnd, kTimerPreviewShow);
            KillTimer(m_glassBgHwnd, kTimerPreviewHide);
            m_pendingPreviewIdx = -1;
            if (m_ctx) {
                m_ctx->Preview().RequestHideDelayed(this, 250);
            }
            if (m_ctx) {
                m_ctx->RequestFrame();
            }
            return 0;
        case WM_CANCELMODE:
        case WM_KILLFOCUS:
        case WM_CAPTURECHANGED: {
            HWND cap = GetCapture();
            if (cap && (cap == m_barHitHwnd || cap == m_glassBgHwnd)) {
                ReleaseCapture();
            }
            if (m_isDraggingBarItem) {
                m_isDraggingBarItem = false;
                m_dragItemIdx = -1;
                SaveTaskbarOrder();
                m_barDirty = true;
                if (m_ctx) {
                    m_ctx->RequestFrame();
                }
            } else {
                m_dragItemIdx = -1;
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            if (m_ctx && m_ctx->ConfigMgr().Config().unifiedBarMode) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                const float cur = m_audio.Volume();
                const float step = (delta > 0) ? 0.04f : -0.04f;
                m_audio.SetVolume(std::clamp(cur + step, 0.0f, 1.0f));
                m_barDirty = true;
                m_ctx->RequestFrame();
                return 0;
            }
            break;
        }
        case WM_LBUTTONUP: {
            HWND cap = GetCapture();
            if (cap && (cap == m_barHitHwnd || cap == m_glassBgHwnd)) {
                ReleaseCapture();
            }
            const float dpi = m_dpiScale > 0.0f ? m_dpiScale : 1.0f;
            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / dpi;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / dpi;
            const float upDx = dipX - m_dragDownX;
            const float upDy = dipY - m_dragDownY;
            const bool movedBeyondThreshold = (m_dragItemIdx > 0 && (upDx * upDx + upDy * upDy >= 25.0f));
            // 强状态锁：只要发生过拖拽（m_isDraggingBarItem / m_barDragCommitted / 位移 >= 5 DIP），松手绝不打开应用
            if (m_isDraggingBarItem || m_barDragCommitted || movedBeyondThreshold) {
                const bool needSave = m_isDraggingBarItem;
                m_isDraggingBarItem = false;
                m_barDragCommitted = false;
                m_dragItemIdx = -1;
                if (needSave) {
                    SaveTaskbarOrder();
                }
                m_barDirty = true;
                if (m_ctx) {
                    m_ctx->RequestFrame();
                }
                return 0;
            }
            m_dragItemIdx = -1;
            m_barDragCommitted = false;
            const int hit = HitTestBarItem(dipX, dipY);
            auto ptInR = [](const D2D1_RECT_F& r, float x, float y) {
                return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
            };
            const bool isUnified = m_ctx && m_ctx->ConfigMgr().Config().unifiedBarMode;
            if (hit >= 0) {
                m_pendingFullscreenHide = false;
                ActivateBarItem(hit);
            } else if (isUnified && ptInR(m_searchPillLocal, dipX, dipY)) {
                m_pendingFullscreenHide = false;
                HidePreviewWindow();
                HideDuoQuickPopup();
                m_ctx->ToggleLauncher();
            } else if (isUnified && ptInR(m_mediaPrevLocal, dipX, dipY)) {
                m_ctx->Media().TrySkipPrevious();
            } else if (isUnified && ptInR(m_mediaPlayLocal, dipX, dipY)) {
                m_ctx->Media().TryTogglePlayPause();
            } else if (isUnified && ptInR(m_mediaNextLocal, dipX, dipY)) {
                m_ctx->Media().TrySkipNext();
            } else if (dipX >= m_clockPillLocal.left && dipX <= m_clockPillLocal.right &&
                       dipY >= m_clockPillLocal.top && dipY <= m_clockPillLocal.bottom) {
                // 点击右岛时间胶囊：发送 Win + N 呼出/收起 Windows 11 通知中心与日历
                m_pendingFullscreenHide = false;
                HidePreviewWindow();
                HideDuoQuickPopup();
                INPUT inputs[4]{};
                inputs[0].type = INPUT_KEYBOARD; inputs[0].ki.wVk = VK_LWIN;
                inputs[1].type = INPUT_KEYBOARD; inputs[1].ki.wVk = 'N';
                inputs[2].type = INPUT_KEYBOARD; inputs[2].ki.wVk = 'N'; inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
                inputs[3].type = INPUT_KEYBOARD; inputs[3].ki.wVk = VK_LWIN; inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
                SendInput(4, inputs, sizeof(INPUT));
            } else if (m_pendingFullscreenHide) {
                m_pendingFullscreenHide = false;
                OnFullscreenChanged(true);
            }
            return 0;
        }
        case WM_RBUTTONUP: {
            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
            const int hit = HitTestBarItem(dipX, dipY);
            if (hit <= 0 || hit >= static_cast<int>(m_barItems.size()) || m_barItems[hit].onRightSide) {
                return 0;
            }
            HidePreviewWindow();
            auto itemCopy = m_barItems[hit];
            itemCopy.windows.erase(std::remove_if(itemCopy.windows.begin(), itemCopy.windows.end(), [](HWND h) {
                return !h || !IsWindow(h);
            }), itemCopy.windows.end());

            HMENU menu = CreatePopupMenu();
            if (!menu) return 0;
            constexpr UINT kCmdActivate = 1001;
            constexpr UINT kCmdNewWin = 1002;
            constexpr UINT kCmdCloseOne = 1003;
            constexpr UINT kCmdCloseAll = 1004;

            AppendMenuW(menu, MF_STRING, kCmdActivate, itemCopy.windows.empty() ? L"打开应用" : L"切换 / 还原窗口");
            if (!itemCopy.fullPath.empty()) {
                AppendMenuW(menu, MF_STRING, kCmdNewWin, L"新开窗口");
            }
            if (!itemCopy.windows.empty()) {
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(menu, MF_STRING, kCmdCloseOne, L"关闭窗口");
                if (itemCopy.windows.size() >= 2) {
                    AppendMenuW(menu, MF_STRING, kCmdCloseAll, L"关闭所有窗口");
                }
            }

            POINT screenPt{};
            GetCursorPos(&screenPt);
            HWND menuOwner = m_barHitHwnd ? m_barHitHwnd : m_glassBgHwnd;
            // Win32 无焦点窗弹菜单铁律：先 SetForegroundWindow，结束后 PostMessage(WM_NULL)
            SetForegroundWindow(menuOwner);
            const UINT cmd = TrackPopupMenuEx(
                menu,
                TPM_LEFTALIGN | TPM_BOTTOMALIGN | TPM_RETURNCMD | TPM_RIGHTBUTTON,
                screenPt.x, screenPt.y, menuOwner, nullptr);
            PostMessageW(menuOwner, WM_NULL, 0, 0);
            DestroyMenu(menu);

            if (cmd == kCmdActivate) {
                ActivateBarItem(hit);
            } else if (cmd == kCmdNewWin && !itemCopy.fullPath.empty()) {
                std::wstring launchPath = itemCopy.fullPath;
                std::thread([p = std::move(launchPath)]() {
                    ShellExecuteW(nullptr, L"open", p.c_str(), nullptr, nullptr, SW_SHOWDEFAULT);
                }).detach();
            } else if (cmd == kCmdCloseOne && !itemCopy.windows.empty()) {
                HWND h = itemCopy.windows.front();
                if (m_ctx) m_ctx->Preview().OnTargetWindowMinimizedOrDestroyed(h);
                PostMessageW(h, WM_CLOSE, 0, 0);
            } else if (cmd == kCmdCloseAll) {
                for (HWND h : itemCopy.windows) {
                    if (h && IsWindow(h)) {
                        if (m_ctx) m_ctx->Preview().OnTargetWindowMinimizedOrDestroyed(h);
                        PostMessageW(h, WM_CLOSE, 0, 0);
                    }
                }
            }
            return 0;
        }
        case WM_CONTEXTMENU:
            return 0;
        default:
            break;
        }
    }
    if (msg == WM_APP + 219 && m_enabled && m_barMode) {
        TriggerAsyncBarRefresh();
        return 0;
    }
    if (msg == kMsgBarSnapshotReady && m_enabled && m_barMode) {
        ApplyBarSnapshot(reinterpret_cast<void*>(lParam));
        return 0;
    }
    if (msg == kMsgTrayOverflowReady && m_enabled && m_barMode) {
        if (!m_trayOverflowScanInFlight.load(std::memory_order_acquire) &&
            ((m_duoPopupHwnd && m_duoPopupMode == 3) || m_duoTargetExpanded)) {
            ShowDuoQuickPopup(3);
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerAsyncBarRefresh) {
        KillTimer(m_glassBgHwnd, kTimerAsyncBarRefresh);
        TriggerAsyncBarRefresh();
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerPwaIconRecheck) {
        KillTimer(m_glassBgHwnd, kTimerPwaIconRecheck);
        TriggerAsyncBarRefresh();
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerInitSync) {
        KillTimer(m_glassBgHwnd, kTimerInitSync);
        if (m_enabled && !m_fullscreenHidden) {
            // 优先异步拉起任务栏图标刷新，确保图标瞬间点亮，不被音频/亮度 COM 初始化阻塞
            TriggerAsyncBarRefresh();
            if (!m_deferredHwInitDone) {
                m_deferredHwInitDone = true;
                m_audio.Initialize(m_glassBgHwnd, kMsgAudioChanged);
                m_brightness.Initialize(m_glassBgHwnd, kMsgBrightnessChanged);
            }
            // 启动 800ms 后后台向全部 HWND_MESSAGE 与隐藏顶层窗补发一次 TaskbarCreated，提前把存量后台托盘收集齐全
            std::thread([]() {
                Sleep(800);
                BroadcastTaskbarCreatedToAllWindows();
            }).detach();
            if (m_ctx) {
                m_ctx->LogStartupMilestone("StatusBar_DeferredSyncDone");
            }
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerBarTick && m_barMode && m_ctx) {
        // 每 5 秒异步刷新一次运行中应用列表（0ms 主线程阻塞）
        const ULONGLONG now = GetTickCount64();
        if (now - m_barRefreshTick >= 5000) {
            m_barRefreshTick = now;
            TriggerAsyncBarRefresh();
        }
        // 监测托盘图标高频闪烁提醒（微信/QQ 空白帧切换）+ explorer 旁路 HSHELL_FLASH
        if (HANDLE hMap = OpenFileMappingW(FILE_MAP_READ, FALSE, kTraySpyMapName)) {
            if (const auto* mem = static_cast<const TraySpySharedMem*>(
                    MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, sizeof(TraySpySharedMem)))) {
                if (mem->magic == kTraySpyMagic) {
                    if (mem->lastFlashSeq != m_lastTapFlashSeq && mem->lastFlashHwnd != 0 &&
                        mem->lastFlashMs != 0 && (now - mem->lastFlashMs) <= 4000) {
                        m_lastTapFlashSeq = mem->lastFlashSeq;
                        HWND fh = reinterpret_cast<HWND>(static_cast<uintptr_t>(mem->lastFlashHwnd));
                        if (fh && IsWindow(fh)) {
                            m_ctx->MarkHwndFlashing(fh);
                        }
                    }
                    for (uint32_t i = 0; i < kTraySpyMaxItems; ++i) {
                        const auto& rec = mem->items[i];
                        if (rec.active && rec.iconChangeBurst >= 2 && rec.lastIconChangeMs != 0 &&
                            (now - rec.lastIconChangeMs) <= 3000 && rec.pid != 0) {
                            HWND targetHwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(rec.hwnd));
                            if (targetHwnd && IsWindow(targetHwnd)) {
                                m_ctx->MarkHwndFlashing(targetHwnd);
                            }
                        }
                    }
                }
                UnmapViewOfFile(mem);
            }
            CloseHandle(hMap);
        }
        // 有新消息呼吸动画或跨分钟时触发重绘；空闲无闪烁时 0.0% CPU
        SYSTEMTIME lt{};
        GetLocalTime(&lt);
        if ((m_ctx->HasAnyFlashingApp() || static_cast<int>(lt.wMinute) != m_lastClockMinute) && !m_duoAnimating) {
            m_lastClockMinute = static_cast<int>(lt.wMinute);
            RenderBarFrame();
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerTrayOverflowCleanup) {
        KillTimer(m_glassBgHwnd, kTimerTrayOverflowCleanup);
        DesktopHelper::EndTempTrayAccess();
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerPreviewGuard) {
        if (!m_previewHwnd || !IsWindowVisible(m_previewHwnd)) {
            KillTimer(m_glassBgHwnd, kTimerPreviewGuard);
            m_previewLeaveAt = 0;
            return 0;
        }
        // 前台窗口切换时立刻关闭预览浮窗
        HWND curFg = GetForegroundWindow();
        if (m_previewOpenedFgHwnd && curFg != m_previewOpenedFgHwnd && curFg != m_previewHwnd) {
            HidePreviewWindow();
            return 0;
        }
        POINT pt{};
        GetCursorPos(&pt);
        RECT popRc{};
        GetWindowRect(m_previewHwnd, &popRc);

        bool inSafeZone = PtInRect(&popRc, pt) != FALSE;
        if (!inSafeZone && m_previewAppIdx > 0 && m_previewAppIdx < static_cast<int>(m_barItems.size())) {
            const D2D1_RECT_F& ir = m_barItems[m_previewAppIdx].rect;
            RECT trigRc{
                m_bgWinX + static_cast<LONG>(std::lround(ir.left * m_dpiScale)),
                m_bgWinY + static_cast<LONG>(std::lround(ir.top * m_dpiScale)),
                m_bgWinX + static_cast<LONG>(std::lround(ir.right * m_dpiScale)),
                m_bgWinY + static_cast<LONG>(std::lround(ir.bottom * m_dpiScale))
            };
            // 透明桥接区：连接触发图标上沿与浮窗下沿，避免鼠标跨缝时提前消失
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

        // 在安全区外发生鼠标点击 → 立刻关闭预览与全屏 Peek
        if (!inSafeZone &&
            (((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
             ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0))) {
            HidePreviewWindow();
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
            HidePreviewWindow();
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerDuoHoverGuard) {
        if (!m_duoTargetExpanded) {
            KillTimer(m_glassBgHwnd, kTimerDuoHoverGuard);
            m_duoLeaveAt = 0;
            return 0;
        }
        // 正在拖拽亮度/音量滑块或原生溢出托盘打开期间，绝对不自动收起
        if (m_duoPopupDragSlider != 0) {
            m_duoLeaveAt = 0;
            return 0;
        }
        HWND ov1 = FindWindowW(L"NotifyIconOverflowWindow", nullptr);
        HWND ov2 = FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr);
        if ((ov1 && IsWindowVisible(ov1)) || (ov2 && IsWindowVisible(ov2))) {
            m_duoLeaveAt = 0;
            return 0;
        }
        POINT pt{};
        GetCursorPos(&pt);
        const bool inside = IsPointInDuoUnionRect(pt);
        if (inside) {
            m_duoLeaveAt = 0;
            return 0;
        }
        // 在联合热区外点击鼠标左/右键 → 关闭浮窗并解锁中岛
        if (!m_duoAnimating &&
            (((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
             ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0))) {
            m_duoLeaveAt = 0;
            if (m_duoPopupHwnd != nullptr) {
                HideDuoQuickPopup();
                return 0;
            }
            KillTimer(m_glassBgHwnd, kTimerDuoHoverGuard);
            StartDuoAnimation(false);
            return 0;
        }
        // 只要托盘或快捷浮窗处于打开状态，完全挂起 hover-out 收起，锁定中岛展开态
        if (m_duoPopupHwnd != nullptr) {
            m_duoLeaveAt = 0;
            return 0;
        }
        if (m_duoAnimating) {
            return 0;
        }
        const ULONGLONG nowTick = GetTickCount64();
        if (m_duoLeaveAt == 0) {
            m_duoLeaveAt = nowTick;
            return 0;
        }
        if (nowTick - m_duoLeaveAt >= 280) {
            m_duoLeaveAt = 0;
            KillTimer(m_glassBgHwnd, kTimerDuoHoverGuard);
            StartDuoAnimation(false);
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerPeekShow) {
        KillTimer(m_glassBgHwnd, kTimerPeekShow);
        if (m_pendingPeekTargetHwnd && m_previewHwnd && IsWindowVisible(m_previewHwnd) && m_previewHoverCard >= 0) {
            ShowAeroPeek(m_pendingPeekTargetHwnd);
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerPreviewShow) {
        KillTimer(m_glassBgHwnd, kTimerPreviewShow);
        if (!m_isDraggingBarItem && m_pendingPreviewIdx > 0 && m_pendingPreviewIdx == m_hoverItem) {
            ShowPreviewForItem(m_pendingPreviewIdx);
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerPreviewHide) {
        KillTimer(m_glassBgHwnd, kTimerPreviewHide);
        POINT pt{};
        GetCursorPos(&pt);
        RECT pr{};
        bool inPreview = m_previewHwnd && IsWindowVisible(m_previewHwnd) &&
                         GetWindowRect(m_previewHwnd, &pr) && PtInRect(&pr, pt);
        bool inBarIcon = false;
        if (!inPreview && m_glassBgHwnd && m_hoverItem > 0) {
            POINT c = pt;
            ScreenToClient(m_glassBgHwnd, &c);
            const float dx = static_cast<float>(c.x) / m_dpiScale;
            const float dy = static_cast<float>(c.y) / m_dpiScale;
            inBarIcon = (HitTestBarItem(dx, dy) == m_previewAppIdx);
        }
        if (!inPreview && !inBarIcon) {
            HidePreviewWindow();
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerDuoAnim) {
        StepDuoAnimation();
        RenderBarFrame();
        return 0;
    }
    // 右岛伸缩动画：只在需要动的时候以 16ms 跑，静止时不占 CPU
    if (msg == WM_TIMER && wParam == kTimerIslandAnim) {
        const bool settled = std::abs(m_rightExpandT - (m_rightExpanded ? 1.0f : 0.0f)) < 0.002f;
        bool anyHoverAnim = false;
        for (float v : m_itemHoverT) {
            if (v > 0.001f && v < 0.999f) {
                anyHoverAnim = true;
                break;
            }
        }
        if (settled && !anyHoverAnim && !m_rightHovered) {
            KillTimer(m_glassBgHwnd, kTimerIslandAnim);
        }
        return 0;
    }
    return DefWindowProcW(m_glassBgHwnd, msg, wParam, lParam);
}


void StatusBarModule::OnFullscreenChanged(bool isFullscreen) {
    if (!m_enabled) {
        m_fullscreenHidden = isFullscreen;
        UpdateFullscreenHooks();
        return;
    }
    if (isFullscreen) {
        // 全屏按 Win 键呼出后进入固定态：在用户再次点击全屏屏幕之前绝不自动隐藏状态栏
        if (m_fullscreenWinPinned) {
            return;
        }
        // 关键：全屏游戏里按 Win 呼出开始菜单后，点击状态栏图标的 WM_LBUTTONDOWN 会先关闭开始菜单、
        // 让全屏游戏瞬间重获焦点并触发 OnFullscreenChanged(true)。若此时立刻 SW_HIDE 状态栏，
        // 会吃掉紧随其后的 WM_LBUTTONUP 导致点击应用完全无响应！此处检测到正在按键或预览选窗则延迟隐藏。
        if (m_dragItemIdx >= 0 || (m_ctx && m_ctx->Preview().IsVisible() && m_ctx->Preview().CurrentOwner() == this)) {
            m_pendingFullscreenHide = true;
            return;
        }
        m_pendingFullscreenHide = false;
        m_fullscreenHidden = true;
        HideDuoQuickPopup();
        HideAeroPeek();
        HidePreviewWindow();
        if (m_glassBgHwnd) {
            ShowWindow(m_glassBgHwnd, SW_HIDE);
        }
        if (m_barHitHwnd) {
            ShowWindow(m_barHitHwnd, SW_HIDE);
        }
        if (m_duoHitHwnd) {
            ShowWindow(m_duoHitHwnd, SW_HIDE);
        }
        UpdateFullscreenHooks();
    } else {
        m_pendingFullscreenHide = false;
        m_fullscreenHidden = false;
        m_fullscreenWinPinned = false;
        if (m_glassBgHwnd) {
            ShowWindow(m_glassBgHwnd, SW_SHOWNOACTIVATE);
            SetWindowPos(m_glassBgHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
        if (m_barHitHwnd && m_barMode) {
            SyncBarHitWindow(true);
            ShowWindow(m_barHitHwnd, SW_SHOWNOACTIVATE);
        }
        if (m_duoHitHwnd) {
            ShowWindow(m_duoHitHwnd, SW_SHOWNOACTIVATE);
            SetWindowPos(m_duoHitHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
        UpdateFullscreenHooks();
        ApplyToSystemTaskbars();
        RenderBarFrame();
    }
}

void StatusBarModule::OnDesktopShown() {
    if (m_enabled && !m_fullscreenHidden) {
        ApplyToSystemTaskbars();
    }
}

void StatusBarModule::OnThemeChanged(bool isLightTheme) {
    m_isLightTheme = isLightTheme;
    m_barDirty = true;
    if (m_enabled) {
        if (m_duoPopupHwnd) {
            RenderDuoQuickPopup();
        }
        ApplyToSystemTaskbars();
        if (m_ctx) m_ctx->RequestFrame();
    }
}

void StatusBarModule::OnDisplayChanged() {
    if (m_enabled) {
        RefreshDpiScale();
        if (m_barMode) {
            RegisterAppBar();
        }
        if (m_ctx && m_glassBgHwnd) {
            m_ctx->ApplyCaptureAffinity(m_glassBgHwnd);
        }
        m_hitRgnPendingSync = true;
        m_barDirty = true;
        ApplyToSystemTaskbars();
        if (m_ctx) m_ctx->RequestFrame();
    }
}

void StatusBarModule::OnDeviceLost() {
    HideDuoQuickPopup();
    HideAeroPeek();
    HidePreviewWindow();
    ReleaseRenderResources();
}

void StatusBarModule::OnDeviceRestored() {
    if (m_enabled && m_glassBgHwnd) {
        if (HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
            SyncAndRenderGlass(mainTray);
        }
    }
}

// ===== 中岛命中窗口的消息处理 =====
LRESULT CALLBACK StatusBarModule::DuoHitWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    StatusBarModule* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<StatusBarModule*>(cs->lpCreateParams);
        if (self) {
            self->m_duoHitHwnd = hwnd;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<StatusBarModule*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (!self) {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    if (msg == WM_ACTIVATE) {
        if (LOWORD(wParam) == WA_INACTIVE && self->m_duoTargetExpanded &&
            !self->IsAnyDuoFlyoutOpen() && self->m_duoPopupDragSlider == 0) {
            self->StartDuoAnimation(false);
        }
        return 0;
    }
    if (msg == WM_MOUSEMOVE) {
        // 中途打断支持：收起动画进行中鼠标再次移入中岛，立刻从当前进度平滑反向展开（550ms）
        if (!self->m_duoTargetExpanded && self->m_duoAnimating && self->m_duoMorphP < 0.98f) {
            self->StartDuoAnimation(true);
            return 0;
        }
        if (self->m_duoTargetExpanded) {
            if (!self->m_trackingLeave) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd;
                TrackMouseEvent(&tme);
                self->m_trackingLeave = true;
            }
            self->m_duoLeaveAt = 0;
            const float duoW = self->m_duoPillLocal.right - self->m_duoPillLocal.left;
            const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / self->m_dpiScale;
            int slot = -1;
            if (xDip >= 14.0f && xDip <= duoW - 14.0f) {
                const float slotW = std::max(1.0f, (duoW - 36.0f) / 6.0f);
                slot = std::clamp(static_cast<int>((xDip - 18.0f) / slotW), 0, 5);
            }
            if (slot != self->m_duoHoverSlot) {
                self->m_duoHoverSlot = slot;
                self->m_barDirty = true;
                if (self->m_ctx) {
                    self->m_ctx->RequestFrame();
                }
            }
        }
        return 0;
    }
    if (msg == WM_MOUSELEAVE) {
        self->m_trackingLeave = false;
        if (self->m_duoHoverSlot != -1) {
            self->m_duoHoverSlot = -1;
            self->m_barDirty = true;
            if (self->m_ctx) {
                self->m_ctx->RequestFrame();
            }
        }
        // 自动收起统一由 kTimerDuoHoverGuard (50ms) 按联合热区 UnionRect 判定，不在离开命中窗瞬间误收
        if (self->m_duoTargetExpanded && self->m_glassBgHwnd) {
            SetTimer(self->m_glassBgHwnd, kTimerDuoHoverGuard, 50, nullptr);
        }
        return 0;
    }
    if (msg == WM_MOUSEWHEEL) {
        if (self->m_duoTargetExpanded) {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            // 悬停亮度槽位（槽位 2）：滚轮实时调节屏幕亮度
            if (self->m_duoHoverSlot == 2) {
                const int step = (delta > 0) ? 5 : -5;
                self->m_brightness.SetBrightnessAsync(std::clamp(self->m_brightness.BrightnessPercent() + step, 0, 100));
                if (self->m_duoPopupHwnd && self->m_duoPopupMode == 1) {
                    self->RenderDuoQuickPopup();
                }
                return 0;
            }
            // 悬停音量槽位（槽位 3）：滚轮实时调节系统音量
            if (self->m_duoHoverSlot == 3) {
                const float step = (delta > 0) ? 0.04f : -0.04f;
                self->m_audio.SyncFromEndpoint();
                if (self->m_audio.IsMuted() && step > 0.0f) {
                    self->m_audio.ToggleMute();
                }
                self->m_audio.SetVolume(std::clamp(self->m_audio.Volume() + step, 0.0f, 1.0f));
                self->m_barDirty = true;
                self->RenderBarFrame();
                if (self->m_duoPopupHwnd && self->m_duoPopupMode == 1) {
                    self->RenderDuoQuickPopup();
                }
                return 0;
            }
        }
    }
    if (msg == WM_LBUTTONDOWN) {
        const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / self->m_dpiScale;
        ClickAuditLog::Instance().Log("DUO", "LBUTTONDOWN xDip=%.1f expanded=%d morphP=%.2f duoW=%.1f",
            xDip, self->m_duoTargetExpanded ? 1 : 0, self->m_duoMorphP,
            self->m_duoPillLocal.right - self->m_duoPillLocal.left);
        self->HandleDuoSlotClick(xDip);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK StatusBarModule::GlassBgWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    StatusBarModule* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<StatusBarModule*>(cs->lpCreateParams);
        if (self) {
            self->m_glassBgHwnd = hwnd;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<StatusBarModule*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        return self->HandleGlassBgMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ============================================================================
// 中岛就地交互：系统输入法切换 + 轻巧液态玻璃音量/电池快捷浮层（绝不跳设置）
// ============================================================================

void StatusBarModule::RegisterAppBar() {
    // 不再注册 SHAppBarMessage，也不在 OnDisplayChanged/SPI_SETWORKAREA 回调链中反向修改工作区（防止消息风暴死循环）
    m_appBarRegistered = false;
}

void StatusBarModule::UnregisterAppBar() {
    m_appBarRegistered = false;
}

bool StatusBarModule::IsAnyDuoFlyoutOpen() const {
    if (m_duoPopupHwnd && IsWindowVisible(m_duoPopupHwnd)) {
        return true;
    }
    HWND ov1 = FindWindowW(L"NotifyIconOverflowWindow", nullptr);
    HWND ov2 = FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr);
    return (ov1 && IsWindowVisible(ov1)) || (ov2 && IsWindowVisible(ov2));
}

bool StatusBarModule::IsPointInDuoUnionRect(POINT pt) const {
    const LONG marginPx = static_cast<LONG>(std::lround(12.0f * m_dpiScale));
    RECT unionRc{};
    bool hasAny = false;
    if (m_duoHitHwnd && GetWindowRect(m_duoHitHwnd, &unionRc)) {
        hasAny = true;
    }
    if (m_duoPopupHwnd && IsWindowVisible(m_duoPopupHwnd)) {
        RECT popRc{};
        if (GetWindowRect(m_duoPopupHwnd, &popRc)) {
            if (hasAny) {
                RECT combined{};
                UnionRect(&combined, &unionRc, &popRc);
                unionRc = combined;
            } else {
                unionRc = popRc;
                hasAny = true;
            }
        }
    }
    if (!hasAny) {
        return false;
    }
    InflateRect(&unionRc, marginPx, marginPx);
    return PtInRect(&unionRc, pt) != FALSE;
}

void StatusBarModule::HandleDuoSlotClick(float localXDip) {
    if (!m_duoTargetExpanded) {
        StartDuoAnimation(true);
        return;
    }
    const float duoW = m_duoPillLocal.right - m_duoPillLocal.left;
    if (localXDip < 12.0f || localXDip > duoW - 12.0f) {
        StartDuoAnimation(false);
        return;
    }
    const float slotW = std::max(1.0f, (duoW - 36.0f) / 6.0f);
    const int slot = std::clamp(static_cast<int>((localXDip - 18.0f) / slotW), 0, 5);
    ClickAuditLog::Instance().Log("DUO", "HandleDuoSlotClick slot=%d xDip=%.1f duoW=%.1f", slot, localXDip, duoW);
    switch (slot) {
    case 0:
        ShowNativeTrayOverflow();
        break;
    case 1:
        HideDuoQuickPopup();
        SwitchSystemInputMethod();
        break;
    case 2: // ☀️ 屏幕亮度
    case 3: // 🔊 系统音量（点击亮度或音量均弹出统一的液态玻璃亮度+音量控制浮层）
        if (m_duoPopupHwnd && m_duoPopupMode == 1) {
            HideDuoQuickPopup();
        } else if (GetTickCount64() - m_lastPopupCloseMs >= 180) {
            ShowDuoQuickPopup(1);
        }
        break;
    case 4:
        HideDuoQuickPopup();
        std::thread([]() {
            HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            DesktopHelper::BeginTempTrayAccess();
            Sleep(50);
            HINSTANCE res = ShellExecuteW(nullptr, L"open", L"ms-availablenetworks:", nullptr, nullptr, SW_SHOWNORMAL);
            if (reinterpret_cast<INT_PTR>(res) <= 32) {
                INPUT inputs[4]{};
                inputs[0].type = INPUT_KEYBOARD; inputs[0].ki.wVk = VK_LWIN;
                inputs[1].type = INPUT_KEYBOARD; inputs[1].ki.wVk = 'A';
                inputs[2].type = INPUT_KEYBOARD; inputs[2].ki.wVk = 'A'; inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
                inputs[3].type = INPUT_KEYBOARD; inputs[3].ki.wVk = VK_LWIN; inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
                SendInput(4, inputs, sizeof(INPUT));
            }
            Sleep(1200);
            DesktopHelper::EndTempTrayAccess();
            if (SUCCEEDED(hrCo)) {
                CoUninitialize();
            }
        }).detach();
        break;
    case 5:
        if (m_duoPopupHwnd && m_duoPopupMode == 2) {
            HideDuoQuickPopup();
        } else if (GetTickCount64() - m_lastPopupCloseMs >= 180) {
            ShowDuoQuickPopup(2);
        }
        break;
    default:
        StartDuoAnimation(false);
        break;
    }
}

void StatusBarModule::SwitchSystemInputMethod() {
    // 若系统安装了多种键盘布局（例如 中文 + 美式英文），用 Win + Space 在布局间切换；
    // 若仅安装了单一中文输入法（如微软拼音/搜狗/微信输入法），单按一次左 Shift 是全系统通用的中/英文模式切换热键！
    const int layoutCount = GetKeyboardLayoutList(0, nullptr);
    if (layoutCount > 1) {
        INPUT inputs[4]{};
        inputs[0].type = INPUT_KEYBOARD; inputs[0].ki.wVk = VK_LWIN;
        inputs[1].type = INPUT_KEYBOARD; inputs[1].ki.wVk = VK_SPACE;
        inputs[2].type = INPUT_KEYBOARD; inputs[2].ki.wVk = VK_SPACE; inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
        inputs[3].type = INPUT_KEYBOARD; inputs[3].ki.wVk = VK_LWIN; inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(4, inputs, sizeof(INPUT));
    } else {
        INPUT inputs[2]{};
        inputs[0].type = INPUT_KEYBOARD; inputs[0].ki.wVk = VK_LSHIFT;
        inputs[1].type = INPUT_KEYBOARD; inputs[1].ki.wVk = VK_LSHIFT; inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, inputs, sizeof(INPUT));
    }

    m_imeChinese = !m_imeChinese;
    m_barDirty = true;
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

void StatusBarModule::HideDuoQuickPopup() {
    if (m_popupMouseHook) {
        UnhookWindowsHookEx(m_popupMouseHook);
        m_popupMouseHook = nullptr;
    }
    if (g_activePopupHookOwner == this) {
        g_activePopupHookOwner = nullptr;
        g_activePopupHwnd = nullptr;
        g_activePopupGlassHwnd = nullptr;
    }
    if (m_duoPopupHwnd) {
        m_lastPopupCloseMs = GetTickCount64();
    }
    m_duoPopupDragSlider = 0;
    m_duoPopupMode = 0;
    for (auto& e : m_trayOverflowItems) {
        e.icon.Reset();
    }
    if (m_popupD2d) {
        m_popupD2d->SetTarget(nullptr);
    }
    m_popupTargetBmp.Reset();
    m_popupDcompVisual.Reset();
    m_popupDcompTarget.Reset();
    m_popupSwapChain.Reset();
    m_popupD2d.Reset();
    if (m_duoPopupHwnd) {
        DestroyWindow(m_duoPopupHwnd);
        m_duoPopupHwnd = nullptr;
    }
    m_duoPopupW = 0;
    m_duoPopupH = 0;
    if (m_ctx) {
        m_ctx->TrimProcessMemory();
    }
}

void StatusBarModule::ShowDuoQuickPopup(int mode) {
    ClickAuditLog::Instance().Log("DUO", "ShowDuoQuickPopup mode=%d items=%zu inFlight=%d",
        mode, m_trayOverflowItems.size(), m_trayOverflowScanInFlight.load() ? 1 : 0);
    if (!m_ctx || !m_glassBgHwnd || (mode != 1 && mode != 2 && mode != 3)) {
        return;
    }
    m_ctx->NotifyTransientPopupOpened(this);
    HidePreviewWindow();
    HideDuoQuickPopup();
    m_duoPopupMode = mode;
    m_trayOverflowHover = -1;
    if (mode == 1) {
        m_audio.SyncFromEndpoint();
    }

    constexpr size_t kTrayGridCols = 5;
    constexpr float kTrayCellDip = 40.0f;
    const size_t trayRows = (mode == 3) ? std::max<size_t>(1, (m_trayOverflowItems.size() + kTrayGridCols - 1) / kTrayGridCols) : 1;
    const float popWDip = (mode == 1) ? 256.0f : ((mode == 2) ? 244.0f : (24.0f + static_cast<float>(kTrayGridCols) * kTrayCellDip));
    const float popHDip = (mode == 1) ? 104.0f
        : ((mode == 2) ? 94.0f
            : (36.0f + static_cast<float>(trayRows) * kTrayCellDip + 10.0f));
    m_duoPopupW = std::max(1, static_cast<int>(std::lround(popWDip * m_dpiScale)));
    m_duoPopupH = std::max(1, static_cast<int>(std::lround(popHDip * m_dpiScale)));

    float anchorCxDip = (m_duoPillLocal.left + m_duoPillLocal.right) * 0.5f;
    if (mode == 3) {
        // 托盘浮窗严格锚定在 ^ 按钮（槽位 0）正上方
        const float duoW = m_duoPillLocal.right - m_duoPillLocal.left;
        const float slotW = (duoW - 36.0f) / 6.0f;
        anchorCxDip = m_duoPillLocal.left + 18.0f + slotW * 0.5f;
    }
    int px = m_bgWinX + static_cast<int>(std::lround(anchorCxDip * m_dpiScale)) - m_duoPopupW / 2;
    int py = m_bgWinY + static_cast<int>(std::lround((m_duoPillLocal.top - 10.0f) * m_dpiScale)) - m_duoPopupH;
    const int monL = m_monitorRect.left + static_cast<int>(std::lround(12.0f * m_dpiScale));
    const int monR = m_monitorRect.right - static_cast<int>(std::lround(12.0f * m_dpiScale));
    if (monR > monL + m_duoPopupW) {
        px = std::clamp(px, monL, monR - m_duoPopupW);
    }
    py = std::max(static_cast<int>(m_monitorRect.top + 8), py);

    HINSTANCE hInst = m_ctx->Instance();
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &StatusBarModule::DuoPopupWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"LiquidGlassDuoQuickPopup";
    RegisterClassExW(&wc);

    // 关键：加 WS_EX_NOACTIVATE，弹出浮层绝不抢夺焦点、绝不触发中岛 WA_INACTIVE 意外收起
    m_duoPopupHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
        L"LiquidGlassDuoQuickPopup", L"", WS_POPUP,
        px, py, m_duoPopupW, m_duoPopupH,
        nullptr, nullptr, hInst, this);
    if (!m_duoPopupHwnd) {
        m_duoPopupMode = 0;
        return;
    }
    ApplyFramelessDwmAttributes(m_duoPopupHwnd);

    auto& g = m_ctx->Graphics();
    Microsoft::WRL::ComPtr<IDXGISurface> surf;
    if (!g.CreateD2DDeviceContext(m_popupD2d) ||
        !g.CreateSwapChainForComposition(static_cast<UINT>(m_duoPopupW), static_cast<UINT>(m_duoPopupH), m_popupSwapChain) ||
        FAILED(m_popupSwapChain->GetBuffer(0, IID_PPV_ARGS(&surf)))) {
        HideDuoQuickPopup();
        return;
    }
    const float dpi = 96.0f * m_dpiScale;
    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi, dpi);
    if (FAILED(m_popupD2d->CreateBitmapFromDxgiSurface(surf.Get(), &props, &m_popupTargetBmp))) {
        HideDuoQuickPopup();
        return;
    }
    m_popupD2d->SetDpi(dpi, dpi);
    m_popupD2d->SetTarget(m_popupTargetBmp.Get());

    if (mode == 3) {
        // 辅助：将 32x32 预乘 BGRA 托盘像素自动裁掉多余透明边距并居中归一化（88% 视框），与 IconCache 图标大小对齐
        auto createNormalizedBgraIcon = [&](const std::vector<uint8_t>& bgra) -> Microsoft::WRL::ComPtr<ID2D1Bitmap1> {
            Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp;
            if (!m_popupD2d || bgra.size() != kTrayIconBytes) return bmp;
            constexpr uint32_t kS = kTrayIconSize;
            uint32_t minX = kS, minY = kS, maxX = 0, maxY = 0;
            bool anyOpaque = false;
            for (uint32_t y = 0; y < kS; ++y) {
                for (uint32_t x = 0; x < kS; ++x) {
                    if (bgra[(y * kS + x) * 4 + 3] > 12) {
                        minX = std::min(minX, x);
                        minY = std::min(minY, y);
                        maxX = std::max(maxX, x);
                        maxY = std::max(maxY, y);
                        anyOpaque = true;
                    }
                }
            }
            const uint8_t* uploadPtr = bgra.data();
            std::vector<uint8_t> normBuf;
            if (anyOpaque && maxX >= minX && maxY >= minY) {
                const uint32_t bw = maxX - minX + 1;
                const uint32_t bh = maxY - minY + 1;
                const uint32_t side = std::max(bw, bh);
                // 若有效区域明显小于画布（存在大量透明留白），双线性重采样居中到 88% 视框
                if (side < kS - 4 && side >= 6) {
                    normBuf.assign(kTrayIconBytes, 0);
                    const float targetSide = static_cast<float>(kS) * 0.88f;
                    const float scale = static_cast<float>(side) / targetSide;
                    const float dstOffX = (static_cast<float>(kS) - static_cast<float>(bw) / scale) * 0.5f;
                    const float dstOffY = (static_cast<float>(kS) - static_cast<float>(bh) / scale) * 0.5f;
                    for (uint32_t dy = 0; dy < kS; ++dy) {
                        const float sy = (static_cast<float>(dy) + 0.5f - dstOffY) * scale + static_cast<float>(minY) - 0.5f;
                        if (sy < -0.5f || sy > static_cast<float>(kS) - 0.5f) continue;
                        const int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, static_cast<int>(kS - 1));
                        const int y1 = std::clamp(y0 + 1, 0, static_cast<int>(kS - 1));
                        const float fy = std::clamp(sy - static_cast<float>(y0), 0.0f, 1.0f);
                        for (uint32_t dx = 0; dx < kS; ++dx) {
                            const float sx = (static_cast<float>(dx) + 0.5f - dstOffX) * scale + static_cast<float>(minX) - 0.5f;
                            if (sx < -0.5f || sx > static_cast<float>(kS) - 0.5f) continue;
                            const int x0 = std::clamp(static_cast<int>(std::floor(sx)), 0, static_cast<int>(kS - 1));
                            const int x1 = std::clamp(x0 + 1, 0, static_cast<int>(kS - 1));
                            const float fx = std::clamp(sx - static_cast<float>(x0), 0.0f, 1.0f);
                            for (int c = 0; c < 4; ++c) {
                                const float p00 = static_cast<float>(bgra[(static_cast<size_t>(y0) * kS + x0) * 4 + c]);
                                const float p10 = static_cast<float>(bgra[(static_cast<size_t>(y0) * kS + x1) * 4 + c]);
                                const float p01 = static_cast<float>(bgra[(static_cast<size_t>(y1) * kS + x0) * 4 + c]);
                                const float p11 = static_cast<float>(bgra[(static_cast<size_t>(y1) * kS + x1) * 4 + c]);
                                const float val = (p00 * (1.0f - fx) + p10 * fx) * (1.0f - fy) +
                                                  (p01 * (1.0f - fx) + p11 * fx) * fy;
                                normBuf[(dy * kS + dx) * 4 + c] = static_cast<uint8_t>(std::clamp(std::lround(val), 0l, 255l));
                            }
                        }
                    }
                    uploadPtr = normBuf.data();
                }
            }
            D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            m_popupD2d->CreateBitmap(D2D1::SizeU(kS, kS), uploadPtr, kS * 4, &bp, &bmp);
            return bmp;
        };

        // 为每个后台托盘项在 m_popupD2d 上加载真实适配图标
        m_popupD2d->SetTarget(nullptr);
        for (auto& entry : m_trayOverflowItems) {
            entry.icon.Reset();
            std::wstring exeLower;
            std::wstring pathLower;
            if (!entry.exePath.empty()) {
                pathLower = entry.exePath;
                std::transform(pathLower.begin(), pathLower.end(), pathLower.begin(), [](wchar_t c) {
                    return static_cast<wchar_t>(std::towlower(c));
                });
                exeLower = std::filesystem::path(pathLower).filename().wstring();
            }
            const bool isGenericHost = (exeLower == L"explorer.exe" || exeLower == L"rundll32.exe" || exeLower == L"svchost.exe");
            const bool isWindowsApps = (pathLower.find(L"\\windowsapps\\") != std::wstring::npos);

            if (isGenericHost) {
                // 系统蓝牙/安全弹出/安全中心等：优先用真实托盘 BGRA（如无再取系统组件高清原生图标）
                if (entry.hasBgra && entry.iconBgra.size() == kTrayIconBytes) {
                    entry.icon = createNormalizedBgraIcon(entry.iconBgra);
                }
                if (!entry.icon) {
                    std::wstring sysIconSrc;
                    if (entry.name.find(L"蓝牙") != std::wstring::npos || entry.name.find(L"Bluetooth") != std::wstring::npos) {
                        sysIconSrc = L"C:\\Windows\\System32\\bthprops.cpl";
                    } else if (entry.name.find(L"安全删除") != std::wstring::npos || entry.name.find(L"Safely Remove") != std::wstring::npos) {
                        sysIconSrc = L"C:\\Windows\\System32\\hotplug.dll";
                    } else if (entry.name.find(L"安全") != std::wstring::npos || entry.name.find(L"Security") != std::wstring::npos) {
                        sysIconSrc = L"C:\\Windows\\System32\\SecurityHealthSystray.exe";
                    }
                    if (!sysIconSrc.empty()) {
                        entry.icon = m_ctx->Icons().GetIconBitmap(
                            m_popupD2d.Get(), m_ctx->Graphics().WICFactory(),
                            sysIconSrc, sysIconSrc, 0, 64);
                    }
                }
            } else if (isWindowsApps && entry.hasBgra && entry.iconBgra.size() == kTrayIconBytes) {
                // MSIX / UWP 应用（如 ChatGPT 等）：exe 往往无 Win32 图标资源，优先用真实托盘 BGRA
                entry.icon = createNormalizedBgraIcon(entry.iconBgra);
            } else if (!entry.exePath.empty()) {
                // 普通桌面应用优先使用 64px 高清应用图标（消除 32px 低像素发糊）
                entry.icon = m_ctx->Icons().GetIconBitmap(
                    m_popupD2d.Get(), m_ctx->Graphics().WICFactory(),
                    entry.exePath, entry.exePath, 0, 64);
            }
            if (!entry.icon && entry.hasBgra && entry.iconBgra.size() == kTrayIconBytes) {
                entry.icon = createNormalizedBgraIcon(entry.iconBgra);
            }
        }
        m_popupD2d->SetTarget(m_popupTargetBmp.Get());
    }

    IDCompositionDesktopDevice* dcomp = g.DCompDevice();
    if (!dcomp ||
        FAILED(dcomp->CreateTargetForHwnd(m_duoPopupHwnd, TRUE, &m_popupDcompTarget)) ||
        FAILED(dcomp->CreateVisual(&m_popupDcompVisual)) ||
        FAILED(m_popupDcompVisual->SetContent(m_popupSwapChain.Get())) ||
        FAILED(m_popupDcompTarget->SetRoot(m_popupDcompVisual.Get())) ||
        FAILED(dcomp->Commit())) {
        HideDuoQuickPopup();
        return;
    }

    ShowWindow(m_duoPopupHwnd, SW_SHOWNOACTIVATE);
    ClickAuditLog::Instance().Log("DUO", "ShowDuoQuickPopup SHOWN hwnd=0x%p mode=%d rect=(%d,%d)[%dx%d]",
        static_cast<void*>(m_duoPopupHwnd), mode, px, py, m_duoPopupW, m_duoPopupH);
    // 仅在浮窗打开期间挂装轻量鼠标点击钩子，点击桌面/其他区域或再点 ^ 立即关闭，关闭即卸载（空闲 0 占用）
    g_activePopupHookOwner = this;
    g_activePopupHwnd = m_duoPopupHwnd;
    g_activePopupGlassHwnd = m_glassBgHwnd;
    if (!m_popupMouseHook) {
        m_popupMouseHook = SetWindowsHookExW(WH_MOUSE_LL, &StatusBarModule::PopupOutsideMouseHookProc, nullptr, 0);
    }
    m_duoLeaveAt = 0;
    if (m_glassBgHwnd && m_duoTargetExpanded) {
        SetTimer(m_glassBgHwnd, kTimerDuoHoverGuard, 50, nullptr);
    }
    RenderDuoQuickPopup();
}

void StatusBarModule::HandleDuoPopupSliderAt(int sliderId, float dipX) {
    const float trackL = 48.0f;
    const float trackR = static_cast<float>(m_duoPopupW) / m_dpiScale - 48.0f;
    if (trackR <= trackL + 4.0f) {
        return;
    }
    const float v = std::clamp((dipX - trackL) / (trackR - trackL), 0.0f, 1.0f);
    if (sliderId == 1) {
        m_brightness.SetBrightnessAsync(static_cast<int>(std::lround(v * 100.0f)));
        RenderDuoQuickPopup();
    } else if (sliderId == 2) {
        if (m_audio.IsMuted() && v > 0.01f) {
            m_audio.ToggleMute();
        }
        m_audio.SetVolume(v);
        RenderDuoQuickPopup();
        m_barDirty = true;
        RenderBarFrame();
    }
}

void StatusBarModule::RenderDuoQuickPopup() {
    if (!m_popupD2d || !m_popupSwapChain || !m_ctx || !m_duoPopupHwnd) {
        return;
    }
    using Microsoft::WRL::ComPtr;
    const float wDip = static_cast<float>(m_duoPopupW) / m_dpiScale;
    const float hDip = static_cast<float>(m_duoPopupH) / m_dpiScale;

    if (!m_popupTitleFormat && m_ctx->Graphics().DWriteFactory()) {
        m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
            L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            11.5f, L"zh-CN", &m_popupTitleFormat);
        if (m_popupTitleFormat) {
            m_popupTitleFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            m_popupTitleFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{};
            trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
            ComPtr<IDWriteInlineObject> ellipsis;
            if (SUCCEEDED(m_ctx->Graphics().DWriteFactory()->CreateEllipsisTrimmingSign(m_popupTitleFormat.Get(), &ellipsis))) {
                m_popupTitleFormat->SetTrimming(&trim, ellipsis.Get());
            }
        }
    }
    if (!m_popupBodyFormat && m_ctx->Graphics().DWriteFactory()) {
        m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
            L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            11.0f, L"zh-CN", &m_popupBodyFormat);
        if (m_popupBodyFormat) {
            m_popupBodyFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }

    RECT wr{};
    GetWindowRect(m_duoPopupHwnd, &wr);
    const D2D1_RECT_F card = D2D1::RectF(1.0f, 1.0f, wDip - 1.0f, hDip - 1.0f);

    m_popupD2d->BeginDraw();
    m_popupD2d->SetTransform(D2D1::Matrix3x2F::Identity());
    m_popupD2d->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    const ThemePalette pal = m_ctx->CurrentThemePalette();
    m_ctx->ApplyCaptureAffinity(m_duoPopupHwnd);
    GlassBackdrop::DrawLiquidGlassSurface(
        m_popupD2d.Get(),
        m_ctx->Graphics().D2DFactory(),
        m_ctx->Graphics().BlurredWallpaper(),
        m_monitorRect,
        card,
        16.0f,
        static_cast<float>(wr.left),
        static_cast<float>(wr.top),
        m_dpiScale,
        1.0f,
        pal.isLight,
        false);
    ComPtr<ID2D1SolidColorBrush> surfTint;
    if (SUCCEEDED(m_popupD2d->CreateSolidColorBrush(pal.surfaceFill, &surfTint))) {
        m_popupD2d->FillRoundedRectangle(D2D1::RoundedRect(card, 16.0f, 16.0f), surfTint.Get());
    }
    ComPtr<ID2D1SolidColorBrush> borderBr;
    if (SUCCEEDED(m_popupD2d->CreateSolidColorBrush(pal.innerHighlightTop, &borderBr))) {
        m_popupD2d->DrawRoundedRectangle(D2D1::RoundedRect(card, 16.0f, 16.0f), borderBr.Get(), 0.9f);
    }

    ComPtr<ID2D1SolidColorBrush> whiteBr, dimBr, trackBr;
    m_popupD2d->CreateSolidColorBrush(pal.textPrimary, &whiteBr);
    m_popupD2d->CreateSolidColorBrush(pal.textSecondary, &dimBr);
    m_popupD2d->CreateSolidColorBrush(pal.subPillStroke, &trackBr);

    if (m_duoPopupMode == 1) {
        // 统一亮度 + 音量液态玻璃控制浮层（上排亮度 ☀️ + 滑块 + %，下排静音切换 🔊 + 滑块 + %）
        const float trackL = 48.0f;
        const float trackR = wDip - 48.0f;
        const float trackH = 4.5f;

        auto drawSliderRow = [&](float cy, wchar_t glyph, float frac, int pct) {
            if (m_duoFluentFormat && whiteBr) {
                m_popupD2d->DrawTextW(&glyph, 1, m_duoFluentFormat.Get(),
                                      D2D1::RectF(12.0f, cy - 14.0f, 40.0f, cy + 14.0f), whiteBr.Get());
            }
            if (trackBr) {
                m_popupD2d->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(trackL, cy - trackH * 0.5f, trackR, cy + trackH * 0.5f), 2.25f, 2.25f),
                    trackBr.Get());
            }
            const float thumbX = trackL + (trackR - trackL) * std::clamp(frac, 0.0f, 1.0f);
            if (whiteBr && thumbX > trackL + 1.0f) {
                m_popupD2d->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(trackL, cy - trackH * 0.5f, thumbX, cy + trackH * 0.5f), 2.25f, 2.25f),
                    whiteBr.Get());
            }
            if (whiteBr) {
                m_popupD2d->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, cy), 6.0f, 6.0f), whiteBr.Get());
            }
            if (m_popupTitleFormat && whiteBr) {
                wchar_t pctBuf[16]{};
                swprintf_s(pctBuf, L"%d%%", std::clamp(pct, 0, 100));
                m_popupTitleFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                m_popupD2d->DrawTextW(pctBuf, static_cast<UINT32>(wcslen(pctBuf)), m_popupTitleFormat.Get(),
                                      D2D1::RectF(wDip - 46.0f, cy - 12.0f, wDip - 12.0f, cy + 12.0f), whiteBr.Get());
                m_popupTitleFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            }
        };

        // 上排：屏幕亮度（WMI eDP / DDC/CI）
        const int briPct = m_brightness.BrightnessPercent();
        drawSliderRow(28.0f, L'\uE706', static_cast<float>(briPct) / 100.0f, briPct);

        // 中间极细分隔线
        ComPtr<ID2D1SolidColorBrush> sepBr;
        if (SUCCEEDED(m_popupD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f), &sepBr))) {
            m_popupD2d->DrawLine(D2D1::Point2F(16.0f, 52.0f), D2D1::Point2F(wDip - 16.0f, 52.0f), sepBr.Get(), 0.75f);
        }

        // 下排：系统音量（Core Audio）
        const float vol = m_audio.IsMuted() ? 0.0f : m_audio.Volume();
        const wchar_t volGlyph = m_audio.IsMuted() ? L'\uE74F'
            : (vol <= 0.01f ? L'\uE992' : (vol <= 0.33f ? L'\uE993' : (vol <= 0.66f ? L'\uE994' : L'\uE995')));
        drawSliderRow(76.0f, volGlyph, vol, static_cast<int>(std::lround(vol * 100.0f)));
    } else if (m_duoPopupMode == 2) {
        // 电池信息轻浮层：电量百分比 + 充放电/剩余时间 + 快捷面板入口
        SYSTEM_POWER_STATUS ps{};
        int pct = 100;
        bool charging = false;
        DWORD lifeSec = static_cast<DWORD>(-1);
        if (GetSystemPowerStatus(&ps) && ps.BatteryLifePercent != 255) {
            pct = std::clamp(static_cast<int>(ps.BatteryLifePercent), 0, 100);
            charging = (ps.ACLineStatus == 1) || ((ps.BatteryFlag & 8) != 0);
            lifeSec = ps.BatteryLifeTime;
        }
        if (m_popupTitleFormat && whiteBr) {
            wchar_t title[48]{};
            swprintf_s(title, L"电池  %d%%  %s", pct, charging ? L"· 正在充电" : L"· 使用电池");
            m_popupD2d->DrawTextW(title, static_cast<UINT32>(wcslen(title)), m_popupTitleFormat.Get(),
                                  D2D1::RectF(14.0f, 10.0f, wDip - 14.0f, 30.0f), whiteBr.Get());
        }
        if (m_popupBodyFormat && dimBr) {
            wchar_t sub[64]{};
            if (charging) {
                wcscpy_s(sub, L"已接通电源，电池健康运行中");
            } else if (lifeSec != static_cast<DWORD>(-1) && lifeSec > 60) {
                swprintf_s(sub, L"预计可用约 %u 小时 %u 分钟", lifeSec / 3600u, (lifeSec % 3600u) / 60u);
            } else {
                wcscpy_s(sub, L"正在估算剩余使用时间...");
            }
            m_popupD2d->DrawTextW(sub, static_cast<UINT32>(wcslen(sub)), m_popupBodyFormat.Get(),
                                  D2D1::RectF(14.0f, 30.0f, wDip - 14.0f, 48.0f), dimBr.Get());
        }
        // 进度条
        const float barL = 14.0f;
        const float barR = wDip - 14.0f;
        if (trackBr) {
            m_popupD2d->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(barL, 54.0f, barR, 60.0f), 3.0f, 3.0f), trackBr.Get());
        }
        ComPtr<ID2D1SolidColorBrush> fillBr;
        const D2D1_COLOR_F fc = charging
            ? D2D1::ColorF(0.188f, 0.820f, 0.345f, 0.96f)
            : (pct <= 20 ? D2D1::ColorF(1.0f, 0.271f, 0.227f, 0.96f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f));
        if (SUCCEEDED(m_popupD2d->CreateSolidColorBrush(fc, &fillBr))) {
            const float fw = (barR - barL) * (static_cast<float>(pct) / 100.0f);
            if (fw > 2.0f) {
                m_popupD2d->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(barL, 54.0f, barL + fw, 60.0f), 3.0f, 3.0f), fillBr.Get());
            }
        }
        // 底部轻按钮：打开系统快捷面板（Win + A）
        const D2D1_RECT_F btn = D2D1::RectF(14.0f, 67.0f, wDip - 14.0f, 86.0f);
        ComPtr<ID2D1SolidColorBrush> btnBg;
        if (SUCCEEDED(m_popupD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f), &btnBg))) {
            m_popupD2d->FillRoundedRectangle(D2D1::RoundedRect(btn, 6.0f, 6.0f), btnBg.Get());
        }
        if (m_popupBodyFormat && whiteBr) {
            m_popupBodyFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            const wchar_t* btxt = L"打开系统快捷面板 (Win + A)";
            m_popupD2d->DrawTextW(btxt, static_cast<UINT32>(wcslen(btxt)), m_popupBodyFormat.Get(), btn, whiteBr.Get());
            m_popupBodyFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
    } else if (m_duoPopupMode == 3) {
        // 5 列晶莹液态玻璃后台托盘网格（单行截断标题 + 多开实例编号角标，支持左键/双击/右键原生交互）
        // 统计同名/同 exe 多开次数，给多开实例标序号
        std::unordered_map<std::wstring, int> totalCountByKey;
        std::vector<int> dupIndex(m_trayOverflowItems.size(), 0);
        for (const auto& it : m_trayOverflowItems) {
            const std::wstring k = !it.exePath.empty() ? it.exePath : it.name;
            totalCountByKey[k] += 1;
        }
        std::unordered_map<std::wstring, int> seenSoFar;
        for (size_t i = 0; i < m_trayOverflowItems.size(); ++i) {
            const std::wstring k = !m_trayOverflowItems[i].exePath.empty() ? m_trayOverflowItems[i].exePath : m_trayOverflowItems[i].name;
            const int cur = ++seenSoFar[k];
            if (totalCountByKey[k] > 1) {
                dupIndex[i] = cur;
            }
        }

        std::wstring hdr = L"系统托盘 (" + std::to_wstring(m_trayOverflowItems.size()) + L")";
        if (m_trayOverflowHover >= 0 && m_trayOverflowHover < static_cast<int>(m_trayOverflowItems.size())) {
            std::wstring raw = m_trayOverflowItems[static_cast<size_t>(m_trayOverflowHover)].name;
            // 把换行符折叠为空格分隔符，防止多行 tooltip 撑爆顶栏
            std::wstring clean;
            clean.reserve(raw.size());
            bool prevSpace = false;
            for (wchar_t ch : raw) {
                if (ch == L'\r' || ch == L'\n' || ch == L'\t') {
                    if (!clean.empty() && !prevSpace) {
                        clean += L" · ";
                        prevSpace = true;
                    }
                } else {
                    clean.push_back(ch);
                    prevSpace = false;
                }
            }
            if (dupIndex[static_cast<size_t>(m_trayOverflowHover)] > 0) {
                clean += L" (" + std::to_wstring(dupIndex[static_cast<size_t>(m_trayOverflowHover)]) + L")";
            }
            hdr = std::move(clean);
        }
        if (m_popupTitleFormat && whiteBr) {
            m_popupD2d->DrawTextW(hdr.c_str(), static_cast<UINT32>(hdr.size()), m_popupTitleFormat.Get(),
                                  D2D1::RectF(12.0f, 8.0f, wDip - 12.0f, 28.0f), whiteBr.Get());
        }
        // 顶栏细微玻璃分隔线
        ComPtr<ID2D1SolidColorBrush> sepBr;
        if (SUCCEEDED(m_popupD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f), &sepBr))) {
            m_popupD2d->DrawLine(D2D1::Point2F(12.0f, 31.0f), D2D1::Point2F(wDip - 12.0f, 31.0f), sepBr.Get(), 0.75f);
        }
        if (m_trayOverflowItems.empty()) {
            if (m_popupBodyFormat && dimBr) {
                const wchar_t* emptyTxt = L"当前无后台托盘图标";
                m_popupD2d->DrawTextW(emptyTxt, static_cast<UINT32>(wcslen(emptyTxt)), m_popupBodyFormat.Get(),
                                      D2D1::RectF(12.0f, 38.0f, wDip - 12.0f, 62.0f), dimBr.Get());
            }
        } else {
            ComPtr<ID2D1SolidColorBrush> hovBr, hovRim, badgeBgBr;
            m_popupD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f), &hovBr);
            m_popupD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.36f), &hovRim);
            m_popupD2d->CreateSolidColorBrush(D2D1::ColorF(0.10f, 0.12f, 0.16f, 0.84f), &badgeBgBr);
            ComPtr<IDWriteTextFormat> badgeFmt;
            if (m_ctx && m_ctx->Graphics().DWriteFactory()) {
                if (SUCCEEDED(m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
                        L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
                        DWRITE_FONT_STRETCH_NORMAL, 8.5f, L"zh-CN", &badgeFmt)) && badgeFmt) {
                    badgeFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    badgeFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                }
            }
            constexpr int kCols = 5;
            constexpr float kCell = 40.0f;
            constexpr float kStartX = 12.0f;
            constexpr float kStartY = 36.0f;
            for (int i = 0; i < static_cast<int>(m_trayOverflowItems.size()); ++i) {
                const int col = i % kCols;
                const int row = i / kCols;
                const float x0 = kStartX + static_cast<float>(col) * kCell;
                const float y0 = kStartY + static_cast<float>(row) * kCell;
                const D2D1_RECT_F cellR = D2D1::RectF(x0 + 2.0f, y0 + 2.0f, x0 + kCell - 2.0f, y0 + kCell - 2.0f);
                if (i == m_trayOverflowHover && hovBr) {
                    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(cellR, 10.0f, 10.0f);
                    m_popupD2d->FillRoundedRectangle(rr, hovBr.Get());
                    if (hovRim) {
                        m_popupD2d->DrawRoundedRectangle(rr, hovRim.Get(), 0.85f);
                    }
                }
                const auto& entry = m_trayOverflowItems[static_cast<size_t>(i)];
                if (entry.icon) {
                    m_popupD2d->DrawBitmap(entry.icon.Get(),
                        D2D1::RectF(x0 + 8.0f, y0 + 8.0f, x0 + 32.0f, y0 + 32.0f),
                        1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                } else if (whiteBr) {
                    m_popupD2d->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x0 + 20.0f, y0 + 20.0f), 5.5f, 5.5f), whiteBr.Get());
                }
                // 多开实例右下角数字角标（如 2 个微信 / 2 个雷电模拟器）
                const int dIdx = dupIndex[static_cast<size_t>(i)];
                if (dIdx > 0 && badgeBgBr && whiteBr && badgeFmt) {
                    const D2D1_RECT_F br = D2D1::RectF(x0 + 24.5f, y0 + 24.5f, x0 + 36.5f, y0 + 36.5f);
                    const D2D1_ROUNDED_RECT brr = D2D1::RoundedRect(br, 6.0f, 6.0f);
                    m_popupD2d->FillRoundedRectangle(brr, badgeBgBr.Get());
                    if (hovRim) {
                        m_popupD2d->DrawRoundedRectangle(brr, hovRim.Get(), 0.65f);
                    }
                    const std::wstring numStr = std::to_wstring(dIdx);
                    m_popupD2d->DrawTextW(numStr.c_str(), static_cast<UINT32>(numStr.size()),
                                          badgeFmt.Get(), br, whiteBr.Get());
                }
            }
        }
    }

    if (SUCCEEDED(m_popupD2d->EndDraw())) {
        if (SUCCEEDED(m_popupSwapChain->Present(0, 0))) {
            if (IDCompositionDesktopDevice* dcomp = m_ctx->Graphics().DCompDevice()) {
                dcomp->Commit();
            }
        }
    }
}

LRESULT CALLBACK StatusBarModule::DuoPopupWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    StatusBarModule* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<StatusBarModule*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<StatusBarModule*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (!self) {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }
    if (msg == WM_KEYDOWN && wParam == VK_ESCAPE) {
        self->HideDuoQuickPopup();
        return 0;
    }
    if (msg == WM_MOUSEWHEEL && self->m_duoPopupMode == 1) {
        const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ScreenToClient(hwnd, &pt);
        const float yDip = static_cast<float>(pt.y) / self->m_dpiScale;
        const float hDip = static_cast<float>(self->m_duoPopupH) / self->m_dpiScale;
        if (yDip < hDip * 0.5f) {
            const int step = (delta > 0) ? 5 : -5;
            self->m_brightness.SetBrightnessAsync(std::clamp(self->m_brightness.BrightnessPercent() + step, 0, 100));
            self->RenderDuoQuickPopup();
        } else {
            const float step = (delta > 0) ? 0.04f : -0.04f;
            self->m_audio.SyncFromEndpoint();
            if (self->m_audio.IsMuted() && step > 0.0f) {
                self->m_audio.ToggleMute();
            }
            self->m_audio.SetVolume(std::clamp(self->m_audio.Volume() + step, 0.0f, 1.0f));
            self->RenderDuoQuickPopup();
            self->m_barDirty = true;
            self->RenderBarFrame();
        }
        return 0;
    }
    if (msg == WM_LBUTTONDOWN) {
        const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / self->m_dpiScale;
        const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / self->m_dpiScale;
        const float hDip = static_cast<float>(self->m_duoPopupH) / self->m_dpiScale;
        if (self->m_duoPopupMode == 1) {
            if (yDip < hDip * 0.5f) {
                // 上排：亮度滑块
                self->m_duoPopupDragSlider = 1;
                SetCapture(hwnd);
                self->HandleDuoPopupSliderAt(1, xDip);
            } else {
                // 下排：音量静音切换 / 音量滑块
                if (xDip <= 42.0f) {
                    self->m_audio.ToggleMute();
                    self->RenderDuoQuickPopup();
                    self->m_barDirty = true;
                    self->RenderBarFrame();
                } else {
                    self->m_duoPopupDragSlider = 2;
                    SetCapture(hwnd);
                    self->HandleDuoPopupSliderAt(2, xDip);
                }
            }
        } else if (self->m_duoPopupMode == 2 && yDip >= 64.0f) {
            self->HideDuoQuickPopup();
            INPUT inputs[4]{};
            inputs[0].type = INPUT_KEYBOARD; inputs[0].ki.wVk = VK_LWIN;
            inputs[1].type = INPUT_KEYBOARD; inputs[1].ki.wVk = 'A';
            inputs[2].type = INPUT_KEYBOARD; inputs[2].ki.wVk = 'A'; inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
            inputs[3].type = INPUT_KEYBOARD; inputs[3].ki.wVk = VK_LWIN; inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
            SendInput(4, inputs, sizeof(INPUT));
        } else if (self->m_duoPopupMode == 3 && yDip >= 36.0f && xDip >= 12.0f) {
            const int col = static_cast<int>((xDip - 12.0f) / 40.0f);
            const int row = static_cast<int>((yDip - 36.0f) / 40.0f);
            const int idx = row * 5 + col;
            if (col >= 0 && col < 5 && idx >= 0 && idx < static_cast<int>(self->m_trayOverflowItems.size())) {
                POINT sp{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                ClientToScreen(hwnd, &sp);
                self->InvokeTrayItemByIndex(idx, WM_LBUTTONUP, sp);
            }
        }
        return 0;
    }
    if (msg == WM_RBUTTONUP && self->m_duoPopupMode == 3) {
        const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / self->m_dpiScale;
        const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / self->m_dpiScale;
        if (yDip >= 36.0f && xDip >= 12.0f) {
            const int col = static_cast<int>((xDip - 12.0f) / 40.0f);
            const int row = static_cast<int>((yDip - 36.0f) / 40.0f);
            const int idx = row * 5 + col;
            if (col >= 0 && col < 5 && idx >= 0 && idx < static_cast<int>(self->m_trayOverflowItems.size())) {
                POINT sp{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                ClientToScreen(hwnd, &sp);
                self->InvokeTrayItemByIndex(idx, WM_RBUTTONUP, sp);
            }
        }
        return 0;
    }
    if (msg == WM_LBUTTONDBLCLK && self->m_duoPopupMode == 3) {
        const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / self->m_dpiScale;
        const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / self->m_dpiScale;
        if (yDip >= 36.0f && xDip >= 12.0f) {
            const int col = static_cast<int>((xDip - 12.0f) / 40.0f);
            const int row = static_cast<int>((yDip - 36.0f) / 40.0f);
            const int idx = row * 5 + col;
            if (col >= 0 && col < 5 && idx >= 0 && idx < static_cast<int>(self->m_trayOverflowItems.size())) {
                POINT sp{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                ClientToScreen(hwnd, &sp);
                self->InvokeTrayItemByIndex(idx, WM_LBUTTONDBLCLK, sp);
            }
        }
        return 0;
    }
    if (msg == WM_MOUSEMOVE) {
        if (self->m_duoPopupDragSlider != 0 && (wParam & MK_LBUTTON) != 0) {
            const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / self->m_dpiScale;
            self->HandleDuoPopupSliderAt(self->m_duoPopupDragSlider, xDip);
            return 0;
        }
        if (self->m_duoPopupMode == 3) {
            const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / self->m_dpiScale;
            const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / self->m_dpiScale;
            int idx = -1;
            if (yDip >= 36.0f && xDip >= 12.0f) {
                const int col = static_cast<int>((xDip - 12.0f) / 40.0f);
                const int row = static_cast<int>((yDip - 36.0f) / 40.0f);
                if (col >= 0 && col < 5) {
                    const int cand = row * 5 + col;
                    if (cand >= 0 && cand < static_cast<int>(self->m_trayOverflowItems.size())) {
                        idx = cand;
                    }
                }
            }
            if (idx != self->m_trayOverflowHover) {
                self->m_trayOverflowHover = idx;
                self->RenderDuoQuickPopup();
            }
            return 0;
        }
    }
    if (msg == WM_LBUTTONUP || msg == WM_CAPTURECHANGED || msg == WM_CANCELMODE) {
        if (self->m_duoPopupDragSlider != 0) {
            self->m_duoPopupDragSlider = 0;
            if (GetCapture() == hwnd) {
                ReleaseCapture();
            }
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ============================================================================
// 左岛原生 DWM 实时画面缩略图预览浮窗（60fps 零拷贝 + 精准选窗 + 关闭窗口）
// ============================================================================

void StatusBarModule::UnregisterAllThumbnails() {
    for (auto& card : m_previewCards) {
        if (card.thumb) {
            DwmUnregisterThumbnail(card.thumb);
            card.thumb = nullptr;
        }
    }
    m_previewCards.clear();
}

void StatusBarModule::DestroyPreviewResources() {
    HidePreviewWindow();
    m_previewAppIcon.Reset();
    if (m_previewD2d) {
        m_previewD2d->SetTarget(nullptr);
    }
    m_previewTargetBmp.Reset();
    m_previewDcompVisual.Reset();
    m_previewDcompTarget.Reset();
    m_previewSwapChain.Reset();
    m_previewD2d.Reset();
    if (m_previewHitHwnd) {
        DestroyWindow(m_previewHitHwnd);
        m_previewHitHwnd = nullptr;
    }
    if (m_previewHwnd) {
        DestroyWindow(m_previewHwnd);
        m_previewHwnd = nullptr;
    }
    m_previewBufW = 0;
    m_previewBufH = 0;
    m_previewW = 0;
    m_previewH = 0;
}

void StatusBarModule::HidePreviewWindow() {
    if (m_glassBgHwnd) {
        KillTimer(m_glassBgHwnd, kTimerPreviewShow);
        KillTimer(m_glassBgHwnd, kTimerPreviewHide);
        KillTimer(m_glassBgHwnd, kTimerPreviewGuard);
        KillTimer(m_glassBgHwnd, kTimerPeekShow);
        KillTimer(m_glassBgHwnd, kTimerAsyncBarRefresh);
        KillTimer(m_glassBgHwnd, kTimerPwaIconRecheck);
    }
    m_previewLeaveAt = 0;
    m_previewOpenedFgHwnd = nullptr;
    HideAeroPeek();
    UnregisterAllThumbnails();
    m_previewAppIdx = -1;
    m_pendingPreviewIdx = -1;
    m_previewHoverCard = -1;
    m_previewHoverClose = -1;
    m_previewTrackingLeave = false;
    if (m_ctx) {
        m_ctx->Preview().CancelPendingShow(this);
        if (m_ctx->Preview().CurrentOwner() == this) {
            m_ctx->Preview().HideImmediate();
        }
    }
}

void StatusBarModule::ShowPreviewForItem(int barItemIdx) {
    if (!m_ctx || !m_glassBgHwnd || barItemIdx <= 0 || barItemIdx >= static_cast<int>(m_barItems.size())) {
        return;
    }
    auto& item = m_barItems[barItemIdx];
    item.windows.erase(std::remove_if(item.windows.begin(), item.windows.end(), [](HWND h) {
        return !h || !IsWindow(h);
    }), item.windows.end());
    item.hwnd = item.windows.empty() ? nullptr : item.windows.front();
    if (item.windows.empty()) {
        HidePreviewWindow();
        return;
    }

    HideDuoQuickPopup();
    HideAeroPeek();
    m_previewAppIdx = barItemIdx;

    const float iconCxDip = (item.rect.left + item.rect.right) * 0.5f;
    const int anchorCx = m_bgWinX + static_cast<int>(std::lround(iconCxDip * m_dpiScale));
    const int barTopPx = m_bgWinY + static_cast<int>(std::lround(m_leftPillLocal.top * m_dpiScale));
    const int dockTopPx = m_ctx->VisibleDockTopPx();
    // 消除 Y 轴与 Dock 叠压：取状态栏与可见 Dock 两者更靠上的顶边作为锚点
    const int anchorTopY = (dockTopPx > 0) ? std::min(barTopPx, dockTopPx) : barTopPx;

    RECT trigRc{};
    trigRc.left = m_bgWinX + static_cast<LONG>(std::floor(item.rect.left * m_dpiScale)) - 10;
    trigRc.top = std::min(barTopPx, anchorTopY) - 12;
    trigRc.right = m_bgWinX + static_cast<LONG>(std::ceil(item.rect.right * m_dpiScale)) + 10;
    trigRc.bottom = m_bgWinY + static_cast<LONG>(std::ceil(item.rect.bottom * m_dpiScale)) + 10;

    PreviewRequest req{};
    req.owner = this;
    req.itemKey = L"bar:" + item.exe + L":" + std::to_wstring(barItemIdx);
    req.appPath = item.fullPath;
    req.fallbackTitle = item.exe;
    req.windows = item.windows;
    req.anchorCenterX = anchorCx;
    req.anchorTopY = anchorTopY;
    req.triggerRect = trigRc;
    req.monitorRect = m_monitorRect;
    req.dpiScale = m_dpiScale;
    req.isFlashing = m_ctx->IsExeFlashing(item.exe);
    req.onWindowClosed = [this](HWND) {
        TriggerAsyncBarRefresh();
    };
    req.onWindowActivated = [](HWND) {};

    m_ctx->Preview().RequestShow(std::move(req));
    g_fullscreenHookPreviewHwnd = m_ctx->Preview().RenderHwnd();
}

void StatusBarModule::RenderPreviewWindow() {
    if (!m_previewD2d || !m_previewSwapChain || !m_ctx || !m_previewHwnd) {
        return;
    }
    using Microsoft::WRL::ComPtr;
    const float wDip = static_cast<float>(m_previewW) / m_dpiScale;
    const float hDip = static_cast<float>(m_previewH) / m_dpiScale;

    if (!m_previewTitleFormat && m_ctx->Graphics().DWriteFactory()) {
        m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
            L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            11.0f, L"zh-CN", &m_previewTitleFormat);
        if (m_previewTitleFormat) {
            m_previewTitleFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            m_previewTitleFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            m_previewTitleFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{};
            trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
            ComPtr<IDWriteInlineObject> ellipsis;
            if (SUCCEEDED(m_ctx->Graphics().DWriteFactory()->CreateEllipsisTrimmingSign(m_previewTitleFormat.Get(), &ellipsis))) {
                m_previewTitleFormat->SetTrimming(&trim, ellipsis.Get());
            }
        }
    }

    RECT wr{};
    GetWindowRect(m_previewHwnd, &wr);
    const D2D1_RECT_F outer = D2D1::RectF(1.0f, 1.0f, wDip - 1.0f, hDip - 1.0f);

    m_previewD2d->BeginDraw();
    m_previewD2d->SetTransform(D2D1::Matrix3x2F::Identity());
    m_previewD2d->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    GlassBackdrop::DrawLiquidGlassSurface(
        m_previewD2d.Get(),
        m_ctx->Graphics().D2DFactory(),
        m_ctx->Graphics().BlurredWallpaper(),
        m_monitorRect,
        outer,
        16.0f,
        static_cast<float>(wr.left),
        static_cast<float>(wr.top),
        m_dpiScale,
        1.0f,
        m_isLightTheme,
        false);
    ComPtr<ID2D1SolidColorBrush> darkTint;
    if (SUCCEEDED(m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(0.05f, 0.07f, 0.11f, 0.54f), &darkTint))) {
        m_previewD2d->FillRoundedRectangle(D2D1::RoundedRect(outer, 16.0f, 16.0f), darkTint.Get());
    }

    ComPtr<ID2D1SolidColorBrush> whiteBr, cardBg, cardHoverBg, cardRim, cardHoverRim, closeHoverBg, alertBg, alertRim;
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.94f), &whiteBr);
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f), &cardBg);
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f), &cardHoverBg);
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f), &cardRim);
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.42f), &cardHoverRim);
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.28f, 0.25f, 0.85f), &closeHoverBg);
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.42f, 0.24f, 0.18f), &alertBg);
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.46f, 0.28f, 0.92f), &alertRim);

    for (int i = 0; i < static_cast<int>(m_previewCards.size()); ++i) {
        const auto& c = m_previewCards[i];
        const bool hov = (i == m_previewHoverCard);
        const D2D1_ROUNDED_RECT crr = D2D1::RoundedRect(c.cardRect, 10.0f, 10.0f);
        ID2D1Brush* bgBr = c.isFlashing ? alertBg.Get() : (hov ? cardHoverBg.Get() : cardBg.Get());
        ID2D1Brush* rimBr = c.isFlashing ? alertRim.Get() : (hov ? cardHoverRim.Get() : cardRim.Get());
        if (bgBr) {
            m_previewD2d->FillRoundedRectangle(crr, bgBr);
        }
        if (rimBr) {
            m_previewD2d->DrawRoundedRectangle(crr, rimBr, c.isFlashing ? 1.45f : (hov ? 1.25f : 0.85f));
        }

        // 顶部标题栏：小图标 + 新消息橙红指示点 + 窗口真实标题 + 右上角关闭按钮 ×
        float titleL = c.cardRect.left + 8.0f;
        if (m_previewAppIcon) {
            const D2D1_RECT_F ir = D2D1::RectF(c.cardRect.left + 8.0f, c.cardRect.top + 6.0f,
                                               c.cardRect.left + 22.0f, c.cardRect.top + 20.0f);
            m_previewD2d->DrawBitmap(m_previewAppIcon.Get(), ir, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            titleL += 18.0f;
        }
        if (c.isFlashing && alertRim) {
            m_previewD2d->FillEllipse(D2D1::Ellipse(D2D1::Point2F(titleL + 3.5f, c.cardRect.top + 13.0f), 3.2f, 3.2f), alertRim.Get());
            titleL += 10.0f;
        }
        if (m_previewTitleFormat && whiteBr) {
            const D2D1_RECT_F tr = D2D1::RectF(titleL, c.cardRect.top + 3.0f, c.closeRect.left - 4.0f, c.cardRect.top + 23.0f);
            m_previewD2d->DrawTextW(c.title.c_str(), static_cast<UINT32>(c.title.size()),
                                    m_previewTitleFormat.Get(), tr, whiteBr.Get());
        }

        const bool closeHov = (i == m_previewHoverClose);
        if (closeHov && closeHoverBg) {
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

LRESULT CALLBACK StatusBarModule::PreviewHitWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    StatusBarModule* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<StatusBarModule*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self) {
            self->m_previewHitHwnd = hwnd;
        }
    } else {
        self = reinterpret_cast<StatusBarModule*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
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
        case WM_LBUTTONDOWN:
            ClickAuditLog::Instance().Log("HIT", "PreviewHit WM_LBUTTONDOWN pt=(%d,%d) cap=0x%p",
                                          GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), static_cast<void*>(GetCapture()));
            return 0;
        case WM_MOUSEMOVE:
        case WM_MOUSELEAVE:
        case WM_LBUTTONUP:
            return PreviewWndProc(hwnd, msg, wParam, lParam);
        default:
            break;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK StatusBarModule::PreviewWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    StatusBarModule* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<StatusBarModule*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<StatusBarModule*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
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
        if (self->m_glassBgHwnd) {
            KillTimer(self->m_glassBgHwnd, kTimerPreviewHide);
        }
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
            const auto& c = self->m_previewCards[i];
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
            self->RenderPreviewWindow();
            if (self->m_glassBgHwnd) {
                KillTimer(self->m_glassBgHwnd, kTimerPeekShow);
            }
            if (hovCard >= 0 && hovClose < 0 && hovCard < static_cast<int>(self->m_previewCards.size())) {
                HWND target = self->m_previewCards[hovCard].targetHwnd;
                self->m_pendingPeekTargetHwnd = target;
                if (self->m_peekHwnd && IsWindowVisible(self->m_peekHwnd)) {
                    self->ShowAeroPeek(target);
                } else if (self->m_glassBgHwnd) {
                    SetTimer(self->m_glassBgHwnd, kTimerPeekShow, 180, nullptr);
                }
            } else {
                self->m_pendingPeekTargetHwnd = nullptr;
                self->HideAeroPeek();
            }
        }
        return 0;
    }
    if (msg == WM_MOUSELEAVE) {
        self->m_previewTrackingLeave = false;
        self->m_previewHoverCard = -1;
        self->m_previewHoverClose = -1;
        self->m_pendingPeekTargetHwnd = nullptr;
        self->HideAeroPeek();
        self->RenderPreviewWindow();
        if (self->m_glassBgHwnd) {
            KillTimer(self->m_glassBgHwnd, kTimerPeekShow);
            SetTimer(self->m_glassBgHwnd, kTimerPreviewHide, 250, nullptr);
        }
        return 0;
    }
    if (msg == WM_LBUTTONUP) {
        const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / self->m_dpiScale;
        const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / self->m_dpiScale;
        for (int i = 0; i < static_cast<int>(self->m_previewCards.size()); ++i) {
            const auto& c = self->m_previewCards[i];
            if (xDip >= c.closeRect.left && xDip <= c.closeRect.right &&
                yDip >= c.closeRect.top && yDip <= c.closeRect.bottom) {
                HWND target = c.targetHwnd;
                if (target && IsWindow(target)) {
                    PostMessageW(target, WM_CLOSE, 0, 0);
                }
                const int appIdx = self->m_previewAppIdx;
                if (appIdx > 0 && appIdx < static_cast<int>(self->m_barItems.size())) {
                    auto& wins = self->m_barItems[appIdx].windows;
                    wins.erase(std::remove(wins.begin(), wins.end(), target), wins.end());
                    self->m_barItems[appIdx].hwnd = wins.empty() ? nullptr : wins.front();
                    self->m_barDirty = true;
                    self->RenderBarFrame();
                    if (wins.empty()) {
                        self->HidePreviewWindow();
                    } else {
                        self->ShowPreviewForItem(appIdx);
                    }
                } else {
                    self->HidePreviewWindow();
                }
                return 0;
            }
            if (xDip >= c.cardRect.left && xDip <= c.cardRect.right &&
                yDip >= c.cardRect.top && yDip <= c.cardRect.bottom) {
                HWND target = c.targetHwnd;
                self->HidePreviewWindow();
                self->ActivateSingleWindow(target);
                return 0;
            }
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ============================================================================
// 原生 DWM Aero Peek 全尺寸大窗实时预览（悬停小窗卡片 > 120ms 1:1 透出目标大窗）
// ============================================================================

LRESULT CALLBACK StatusBarModule::PeekWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }
    if (msg == WM_NCHITTEST) {
        return HTTRANSPARENT;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void StatusBarModule::HideAeroPeek() {
    if (m_glassBgHwnd) {
        KillTimer(m_glassBgHwnd, kTimerPeekShow);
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

void StatusBarModule::ShowAeroPeek(HWND targetHwnd) {
    if (!m_ctx || !targetHwnd || !IsWindow(targetHwnd)) {
        HideAeroPeek();
        return;
    }
    if (m_peekHwnd && m_peekTargetHwnd == targetHwnd && m_peekThumb) {
        return;
    }

    const int monW = m_monitorRect.right - m_monitorRect.left;
    const int monH = m_monitorRect.bottom - m_monitorRect.top;
    if (monW <= 0 || monH <= 0) {
        return;
    }

    // 若已存在预览窗，直接切换 DWM 缩略图句柄（零闪烁）
    if (m_peekThumb) {
        DwmUnregisterThumbnail(m_peekThumb);
        m_peekThumb = nullptr;
    }
    m_peekTargetHwnd = targetHwnd;

    if (!m_peekHwnd) {
        HINSTANCE hInst = m_ctx->Instance();
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &StatusBarModule::PeekWndProc;
        wc.hInstance = hInst;
        wc.lpszClassName = L"LiquidGlassPeekHwnd";
        RegisterClassExW(&wc);

        m_peekHwnd = CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
            L"LiquidGlassPeekHwnd", L"", WS_POPUP,
            m_monitorRect.left, m_monitorRect.top, monW, monH,
            nullptr, nullptr, hInst, this);
        if (!m_peekHwnd) {
            m_peekTargetHwnd = nullptr;
            return;
        }

        // 用 4x4 极微 SwapChain + DComp ScaleTransform 平铺全屏 rgba(0,0,0,0.22) 轻压暗层（仅占 64 字节显存）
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

    // 计算目标窗口的真实屏幕矩形（最小化时读取 GetWindowPlacement().rcNormalPosition）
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
    } else {
        if (FAILED(DwmGetWindowAttribute(targetHwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &targetRc, sizeof(targetRc)))) {
            GetWindowRect(targetHwnd, &targetRc);
        }
    }

    if (targetRc.right <= targetRc.left || targetRc.bottom <= targetRc.top) {
        targetRc = m_monitorRect;
    }

    // 注册 1:1 硬件级 DWM 实时大窗合成
    if (SUCCEEDED(DwmRegisterThumbnail(m_peekHwnd, targetHwnd, &m_peekThumb)) && m_peekThumb) {
        DWM_THUMBNAIL_PROPERTIES tp{};
        tp.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
        tp.rcDestination = RECT{
            targetRc.left - m_monitorRect.left,
            targetRc.top - m_monitorRect.top,
            targetRc.right - m_monitorRect.left,
            targetRc.bottom - m_monitorRect.top
        };
        tp.opacity = 255;
        tp.fVisible = TRUE;
        tp.fSourceClientAreaOnly = FALSE;
        DwmUpdateThumbnailProperties(m_peekThumb, &tp);
    }

    // 严格 Z 序：m_previewHwnd > m_duoHitHwnd > m_barHitHwnd > m_glassBgHwnd > m_peekHwnd > 所有普通窗口
    SetWindowPos(m_peekHwnd, HWND_TOPMOST, m_monitorRect.left, m_monitorRect.top, monW, monH,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (m_glassBgHwnd) {
        SetWindowPos(m_glassBgHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
    if (m_barHitHwnd && m_barMode) {
        SetWindowPos(m_barHitHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
    if (m_duoHitHwnd) {
        SetWindowPos(m_duoHitHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
    if (m_previewHwnd) {
        SetWindowPos(m_previewHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
    if (m_previewHitHwnd && IsWindowVisible(m_previewHitHwnd)) {
        SetWindowPos(m_previewHitHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        if (m_previewHwnd) {
            SetWindowPos(m_previewHwnd, m_previewHitHwnd, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
    }
}

} // namespace lg
