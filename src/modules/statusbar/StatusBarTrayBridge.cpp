#include "modules/statusbar/StatusBarInternal.h"

namespace lg::statusbar_internal {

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
    {
        std::filesystem::path liveDir = AppPaths::GetDataDir() / L"tap_cache";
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

} // namespace lg::statusbar_internal

namespace lg {
using namespace statusbar_internal;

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
    WorkerPool::Instance().Post([explorerPid]() {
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
    });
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

// ===== Duo 中岛：点击展开 / 收起，8ms 定时器驱动物理弹簧 =====
bool StatusBarModule::PointInDuoIsland(float xDip, float yDip) const {
    return xDip >= m_duoPillLocal.left && xDip <= m_duoPillLocal.right
        && yDip >= m_duoPillLocal.top  && yDip <= m_duoPillLocal.bottom;
}

namespace {
bool InvokeTrayOverflowViaUiaWithGeometry(
    bool& outOpenedNative,
    float duoL,
    float duoW,
    float duoTop,
    int bgWinX,
    int bgWinY,
    float dpiScale,
    RECT monRect) {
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
                outOpenedNative = true;
            }
            return true;
        }
    }
    return false;
}
} // namespace

bool StatusBarModule::InvokeTrayOverflowViaUia(bool& outOpenedNative) {
    return InvokeTrayOverflowViaUiaWithGeometry(
        outOpenedNative,
        m_duoPillLocal.left,
        m_duoPillLocal.right - m_duoPillLocal.left,
        m_duoPillLocal.top,
        m_bgWinX,
        m_bgWinY,
        m_dpiScale,
        m_monitorRect);
}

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

static bool g_fsWinKeyDown = false;
static bool g_fsWinComboUsed = false;

LRESULT CALLBACK StatusBarModule::FullscreenWinKeyHookProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && g_fullscreenHookGlassHwnd) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        if (kb && (kb->flags & LLKHF_INJECTED) == 0) {
            const bool isWin = (kb->vkCode == VK_LWIN || kb->vkCode == VK_RWIN);
            if (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN) {
                if (isWin) {
                    if (!g_fsWinKeyDown) {
                        g_fsWinKeyDown = true;
                        g_fsWinComboUsed = false;
                    }
                } else if (g_fsWinKeyDown) {
                    g_fsWinComboUsed = true;
                }
            } else if (wParam == WM_KEYUP || wParam == WM_SYSKEYUP) {
                if (isWin) {
                    const bool pureTap = g_fsWinKeyDown && !g_fsWinComboUsed;
                    g_fsWinKeyDown = false;
                    g_fsWinComboUsed = false;
                    // 仅纯单按 Win 键松开时才钉出全屏底栏，避免 Win+D / Win+Shift+S / Win+Tab 误触发
                    if (pureTap) {
                        PostMessageW(g_fullscreenHookGlassHwnd, kMsgFullscreenWinSummon, 0, 0);
                    }
                }
            }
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
    g_fullscreenHookPreviewHwnd = (m_ctx && m_ctx->Preview().RenderHwnd()) ? m_ctx->Preview().RenderHwnd() : m_previewHwnd;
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

    if (!m_trayOverflowScanInFlight || m_trayOverflowScanInFlight->exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    auto scanFlag = m_trayOverflowScanInFlight;

    // 在后台线程 0 阻塞唤起 Windows 原生托盘溢出浮窗（100% 原生内容与左右键菜单，秒开无延迟）
    const float duoL = m_duoPillLocal.left;
    const float duoW = m_duoPillLocal.right - m_duoPillLocal.left;
    const float duoTop = m_duoPillLocal.top;
    const int bgWinX = m_bgWinX;
    const int bgWinY = m_bgWinY;
    const float dpiScale = m_dpiScale;
    const RECT monRect = m_monitorRect;

    const bool posted = WorkerPool::Instance().Post([scanFlag, duoL, duoW, duoTop, bgWinX, bgWinY, dpiScale, monRect]() {
        HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        DesktopHelper::BeginTempTrayAccess();
        Sleep(35);

        bool openedNative = false;
        InvokeTrayOverflowViaUiaWithGeometry(openedNative, duoL, duoW, duoTop, bgWinX, bgWinY, dpiScale, monRect);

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
        scanFlag->store(false, std::memory_order_release);
    });
    if (!posted) {
        scanFlag->store(false, std::memory_order_release);
    }
}

} // namespace lg
