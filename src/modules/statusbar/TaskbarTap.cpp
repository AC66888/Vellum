#include <windows.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <ocidl.h>
#include <oleauto.h>
#include <shellapi.h>
#include <shlobj.h>
#include <xamlom.h>
#include <wrl/client.h>
#pragma comment(lib, "Comctl32.lib")

#include "TraySpyProtocol.h"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Xaml.h>

#include <atomic>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

// {8F4D2A19-6C3E-4B8F-9A21-7E5C4D1B3F09}
constexpr CLSID kTaskbarTapClsid = {
    0x8f4d2a19, 0x6c3e, 0x4b8f, { 0x9a, 0x21, 0x7e, 0x5c, 0x4d, 0x1b, 0x3f, 0x09 }
};

constexpr wchar_t kRestoreEventName[] = L"Local\\LiquidGlass_TaskbarTap_Restore_Event";
constexpr UINT_PTR kTraySpySubclassId = 0x4C475452u;

std::atomic<long> g_moduleRefCount{ 0 };
HANDLE g_traySpyMap = nullptr;
lg::TraySpySharedMem* g_traySpyMem = nullptr;
std::mutex g_traySpyMtx;
HWND g_subclassedTray = nullptr;
UINT g_msgTrayRelay = 0;
UINT g_msgShellHookTap = 0;
UINT g_msgTapDetach = 0;

// 在 explorer.exe 进程内将 HICON 光栅化为 32x32 预乘 BGRA 像素，杜绝跨进程传递裸 HICON
bool RasterizeHIconToPremulBgra32(HICON hIcon, uint8_t outPixels[lg::kTrayIconBytes]) {
    if (!hIcon || !outPixels) {
        return false;
    }
    constexpr int kS = static_cast<int>(lg::kTrayIconSize);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = kS;
    bmi.bmiHeader.biHeight = -kS; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC screenDc = GetDC(nullptr);
    HDC memDc = CreateCompatibleDC(screenDc);
    HBITMAP dib = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (screenDc) {
        ReleaseDC(nullptr, screenDc);
    }
    if (!memDc || !dib || !bits) {
        if (dib) DeleteObject(dib);
        if (memDc) DeleteDC(memDc);
        return false;
    }

    std::memset(bits, 0, lg::kTrayIconBytes);
    HGDIOBJ oldBmp = SelectObject(memDc, dib);
    const BOOL drawn = DrawIconEx(memDc, 0, 0, hIcon, kS, kS, 0, nullptr, DI_NORMAL);
    SelectObject(memDc, oldBmp);

    bool ok = false;
    if (drawn) {
        const auto* src = static_cast<const uint8_t*>(bits);
        bool anyAlpha = false;
        bool anyRgb = false;
        for (uint32_t i = 0; i < lg::kTrayIconBytes; i += 4) {
            if (src[i + 3] != 0) anyAlpha = true;
            if (src[i] != 0 || src[i + 1] != 0 || src[i + 2] != 0) anyRgb = true;
        }
        if (anyAlpha || anyRgb) {
            for (uint32_t i = 0; i < lg::kTrayIconBytes; i += 4) {
                uint8_t b = src[i + 0];
                uint8_t g = src[i + 1];
                uint8_t r = src[i + 2];
                uint8_t a = anyAlpha ? src[i + 3] : ((b | g | r) ? 255u : 0u);
                // 预乘 Alpha（Direct2D D2D1_ALPHA_MODE_PREMULTIPLIED）
                outPixels[i + 0] = static_cast<uint8_t>((static_cast<uint32_t>(b) * a + 127u) / 255u);
                outPixels[i + 1] = static_cast<uint8_t>((static_cast<uint32_t>(g) * a + 127u) / 255u);
                outPixels[i + 2] = static_cast<uint8_t>((static_cast<uint32_t>(r) * a + 127u) / 255u);
                outPixels[i + 3] = a;
            }
            ok = true;
        }
    }

    DeleteObject(dib);
    DeleteDC(memDc);
    return ok;
}

void DispatchTrayClickFromExplorer(const lg::TrayRelayCmd& cmd) {
    HWND targetHwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(cmd.targetHwnd));
    if (!targetHwnd || !IsWindow(targetHwnd) || cmd.uCallbackMessage == 0) {
        return;
    }
    if (cmd.pid != 0) {
        AllowSetForegroundWindow(cmd.pid);
    } else {
        AllowSetForegroundWindow(ASFW_ANY);
    }
    if (cmd.uVersion >= NOTIFYICON_VERSION_4) {
        const WPARAM wp = MAKEWPARAM(static_cast<WORD>(cmd.screenX), static_cast<WORD>(cmd.screenY));
        if (cmd.mouseMsg == WM_LBUTTONUP) {
            PostMessageW(targetHwnd, cmd.uCallbackMessage, wp, MAKELPARAM(WM_LBUTTONDOWN, cmd.uID));
            PostMessageW(targetHwnd, cmd.uCallbackMessage, wp, MAKELPARAM(WM_LBUTTONUP, cmd.uID));
            PostMessageW(targetHwnd, cmd.uCallbackMessage, wp, MAKELPARAM(NIN_SELECT, cmd.uID));
        } else if (cmd.mouseMsg == WM_LBUTTONDBLCLK) {
            PostMessageW(targetHwnd, cmd.uCallbackMessage, wp, MAKELPARAM(WM_LBUTTONDBLCLK, cmd.uID));
            PostMessageW(targetHwnd, cmd.uCallbackMessage, wp, MAKELPARAM(NIN_SELECT, cmd.uID));
        } else if (cmd.mouseMsg == WM_RBUTTONUP) {
            PostMessageW(targetHwnd, cmd.uCallbackMessage, wp, MAKELPARAM(WM_RBUTTONDOWN, cmd.uID));
            PostMessageW(targetHwnd, cmd.uCallbackMessage, wp, MAKELPARAM(WM_RBUTTONUP, cmd.uID));
            PostMessageW(targetHwnd, cmd.uCallbackMessage, wp, MAKELPARAM(WM_CONTEXTMENU, cmd.uID));
        }
    } else {
        const WPARAM wp = static_cast<WPARAM>(cmd.uID);
        const WPARAM v4CoordWp = MAKEWPARAM(static_cast<WORD>(cmd.screenX), static_cast<WORD>(cmd.screenY));
        if (cmd.mouseMsg == WM_LBUTTONUP) {
            PostMessageW(targetHwnd, cmd.uCallbackMessage, wp, static_cast<LPARAM>(WM_LBUTTONDOWN));
            PostMessageW(targetHwnd, cmd.uCallbackMessage, wp, static_cast<LPARAM>(WM_LBUTTONUP));
        } else if (cmd.mouseMsg == WM_LBUTTONDBLCLK) {
            PostMessageW(targetHwnd, cmd.uCallbackMessage, wp, static_cast<LPARAM>(WM_LBUTTONDBLCLK));
        } else if (cmd.mouseMsg == WM_RBUTTONUP) {
            PostMessageW(targetHwnd, cmd.uCallbackMessage, wp, static_cast<LPARAM>(WM_RBUTTONDOWN));
            PostMessageW(targetHwnd, cmd.uCallbackMessage, wp, static_cast<LPARAM>(WM_RBUTTONUP));
            PostMessageW(targetHwnd, cmd.uCallbackMessage, v4CoordWp, MAKELPARAM(WM_CONTEXTMENU, cmd.uID));
        }
    }
}

// Win11 Shell_TrayWnd WM_COPYDATA(dwData == 1) 内部的 32 位兼容 NOTIFYICONDATA 头部
#pragma pack(push, 1)
struct ShellTrayDataHeader {
    DWORD dwUnknown;
    DWORD dwMessage;
};
struct NotifyIconData32Compat {
    DWORD cbSize;
    DWORD hWnd;
    UINT uID;
    UINT uFlags;
    UINT uCallbackMessage;
    DWORD hIcon;
    wchar_t szTip[128];
    DWORD dwState;
    DWORD dwStateMask;
    wchar_t szInfo[256];
    UINT uTimeoutOrVersion;
    wchar_t szInfoTitle[64];
    DWORD dwInfoFlags;
    GUID guidItem;
    DWORD hBalloonIcon;
};
#pragma pack(pop)

void EnsureTraySpySharedMem() {
    std::lock_guard<std::mutex> lock(g_traySpyMtx);
    if (g_traySpyMem) return;
    g_traySpyMap = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
        static_cast<DWORD>(sizeof(lg::TraySpySharedMem)), lg::kTraySpyMapName);
    if (g_traySpyMap) {
        g_traySpyMem = static_cast<lg::TraySpySharedMem*>(
            MapViewOfFile(g_traySpyMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(lg::TraySpySharedMem)));
        if (g_traySpyMem && g_traySpyMem->magic != lg::kTraySpyMagic) {
            ZeroMemory(g_traySpyMem, sizeof(lg::TraySpySharedMem));
            g_traySpyMem->magic = lg::kTraySpyMagic;
        }
    }
}

void RecordTrayCopyData(const COPYDATASTRUCT* cds) {
    if (!cds || cds->dwData != 1 || !cds->lpData ||
        cds->cbData < sizeof(ShellTrayDataHeader) + offsetof(NotifyIconData32Compat, dwState)) {
        return;
    }
    EnsureTraySpySharedMem();
    if (!g_traySpyMem) return;

    const auto* hdr = static_cast<const ShellTrayDataHeader*>(cds->lpData);
    const auto* nid = reinterpret_cast<const NotifyIconData32Compat*>(
        static_cast<const BYTE*>(cds->lpData) + sizeof(ShellTrayDataHeader));

    const HWND targetHwnd = reinterpret_cast<HWND>(static_cast<ULONG_PTR>(nid->hWnd));
    if (!targetHwnd) return;
    DWORD pid = 0;
    GetWindowThreadProcessId(targetHwnd, &pid);

    std::lock_guard<std::mutex> lock(g_traySpyMtx);
    int matchIdx = -1;
    int freeIdx = -1;
    for (uint32_t i = 0; i < lg::kTraySpyMaxItems; ++i) {
        auto& rec = g_traySpyMem->items[i];
        if (rec.active) {
            if (rec.hwnd == static_cast<uint64_t>(reinterpret_cast<uintptr_t>(targetHwnd)) &&
                rec.uID == nid->uID) {
                matchIdx = static_cast<int>(i);
                break;
            }
        } else if (freeIdx < 0) {
            freeIdx = static_cast<int>(i);
        }
    }

    if (hdr->dwMessage == NIM_DELETE) {
        if (matchIdx >= 0) {
            g_traySpyMem->items[matchIdx].active = 0;
            ++g_traySpyMem->seq;
        }
        return;
    }

    int slot = (matchIdx >= 0) ? matchIdx : freeIdx;
    if (slot < 0) return;

    auto& rec = g_traySpyMem->items[slot];
    if (matchIdx < 0) {
        ZeroMemory(&rec, sizeof(rec));
        rec.hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(targetHwnd));
        rec.uID = nid->uID;
        rec.pid = pid;
        rec.active = 1;
    }
    rec.flags |= nid->uFlags;
    if ((nid->uFlags & NIF_MESSAGE) != 0) {
        rec.uCallbackMessage = nid->uCallbackMessage;
    }
    if ((nid->uFlags & NIF_ICON) != 0) {
        const uint64_t nowMs = GetTickCount64();
        if (hdr->dwMessage == NIM_MODIFY) {
            // 微信/QQ 来消息时会高频在「真实图标」与「全透明空白图标」间切换，
            // 因此无论本次 HICON 是否为空白帧都必须计入闪烁脉冲，同时保留最近一次有效图标像素！
            if (rec.lastIconChangeMs != 0 && (nowMs - rec.lastIconChangeMs) <= 1500) {
                rec.iconChangeBurst = (rec.iconChangeBurst < 100u) ? (rec.iconChangeBurst + 1u) : 100u;
            } else {
                rec.iconChangeBurst = 1u;
            }
            rec.lastIconChangeMs = nowMs;
        }
        if (nid->hIcon != 0) {
            HICON hIcon = reinterpret_cast<HICON>(static_cast<ULONG_PTR>(nid->hIcon));
            uint8_t pxBuf[lg::kTrayIconBytes]{};
            if (RasterizeHIconToPremulBgra32(hIcon, pxBuf)) {
                std::memcpy(rec.iconBgra, pxBuf, lg::kTrayIconBytes);
                rec.hasIconPixels = 1;
                ++rec.iconGen;
            }
        }
    }
    if ((nid->uFlags & NIF_TIP) != 0) {
        wcsncpy_s(rec.szTip, nid->szTip, _TRUNCATE);
    }
    if ((nid->uFlags & NIF_GUID) != 0 &&
        cds->cbData >= sizeof(ShellTrayDataHeader) + offsetof(NotifyIconData32Compat, hBalloonIcon)) {
        rec.guidItem = nid->guidItem;
    }
    if (hdr->dwMessage == NIM_SETVERSION &&
        cds->cbData >= sizeof(ShellTrayDataHeader) + offsetof(NotifyIconData32Compat, szInfoTitle)) {
        rec.uVersion = nid->uTimeoutOrVersion;
    }

    uint32_t activeCount = 0;
    for (uint32_t i = 0; i < lg::kTraySpyMaxItems; ++i) {
        if (g_traySpyMem->items[i].active) ++activeCount;
    }
    g_traySpyMem->count = activeCount;
    ++g_traySpyMem->seq;
}

LRESULT CALLBACK TraySpySubclassProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
    UINT_PTR /*uIdSubclass*/, DWORD_PTR /*dwRefData*/) {
    if (msg == WM_COPYDATA && lParam != 0) {
        RecordTrayCopyData(reinterpret_cast<const COPYDATASTRUCT*>(lParam));
    } else if (g_msgShellHookTap != 0 && msg == g_msgShellHookTap) {
        if ((wParam == HSHELL_FLASH || wParam == (HSHELL_REDRAW | 0x8000)) && lParam != 0) {
            EnsureTraySpySharedMem();
            std::lock_guard<std::mutex> lock(g_traySpyMtx);
            if (g_traySpyMem && g_traySpyMem->magic == lg::kTraySpyMagic) {
                g_traySpyMem->lastFlashHwnd = static_cast<uint64_t>(static_cast<uintptr_t>(lParam));
                g_traySpyMem->lastFlashMs = GetTickCount64();
                ++g_traySpyMem->lastFlashSeq;
            }
        }
    } else if (g_msgTapDetach != 0 && msg == g_msgTapDetach) {
        if (g_subclassedTray == hwnd) {
            RemoveWindowSubclass(hwnd, &TraySpySubclassProc, kTraySpySubclassId);
            g_subclassedTray = nullptr;
        }
        return 1;
    } else if (g_msgTrayRelay != 0 && msg == g_msgTrayRelay) {
        lg::TrayRelayCmd cmd{};
        {
            std::lock_guard<std::mutex> lock(g_traySpyMtx);
            if (g_traySpyMem && g_traySpyMem->magic == lg::kTraySpyMagic) {
                cmd = g_traySpyMem->relay;
            }
        }
        DispatchTrayClickFromExplorer(cmd);
        return 1;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

void WriteTapStatus(const char* text);

// 下面两个函数运行在 explorer 进程内。任务栏窗口属于 explorer，
// 从 LiquidGlass.exe 那边跨进程改它的合成属性永远被拒（实测 SetWindowCompositionAttribute
// 与 SetLayeredWindowAttributes 全部返回 false），只有注入进来才能改成功。
struct TaskbarAccentPolicy {
    int accentState;
    int accentFlags;
    DWORD gradientColor;
    int animationId;
};
struct TaskbarCompositionData {
    int attribute;
    void* data;
    ULONG sizeOfData;
};

inline void ApplyTaskbarAccentInProcess(HWND tray, int state, DWORD color) {
    if (!tray) {
        return;
    }
    using Fn = BOOL(WINAPI*)(HWND, TaskbarCompositionData*);
    static Fn fn = nullptr;
    static bool resolved = false;
    if (!resolved) {
        resolved = true;
        fn = reinterpret_cast<Fn>(
            GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute"));
    }
    if (!fn) {
        return;
    }
    TaskbarAccentPolicy policy{ state, 2, color, 0 };
    TaskbarCompositionData data{ 19 /*WCA_ACCENT_POLICY*/, &policy, sizeof(policy) };
    fn(tray, &data);
}

// 去掉 Win11 云母底 + 让任务栏底色透明，下面的液态玻璃层才透得出来。
// 关键：Win11 必须先给任务栏加上 WS_EX_LAYERED（alpha 保持 255 不改变可见度），
// 合成器才会采纳 AccentPolicy；少了这一步，accent 调用会"成功"但被彻底忽略。
void ApplyTaskbarAppearance() {
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!tray) {
        return;
    }

    // 当 Vellum 主动隐藏了原生任务栏（SW_HIDE / Alpha=0）时，绝不覆盖 Alpha=255 或开启亚克力，避免与隐藏策略打架导致任务栏闪现
    if (IsWindowVisible(tray)) {
        const LONG_PTR exStyle = GetWindowLongPtrW(tray, GWL_EXSTYLE);
        if ((exStyle & WS_EX_LAYERED) == 0) {
            SetWindowLongPtrW(tray, GWL_EXSTYLE, exStyle | WS_EX_LAYERED);
        }
        BYTE curAlpha = 255;
        DWORD curFlags = 0;
        if (!GetLayeredWindowAttributes(tray, nullptr, &curAlpha, &curFlags) ||
            (curFlags & LWA_ALPHA) == 0 || curAlpha > 0) {
            SetLayeredWindowAttributes(tray, 0, 255, LWA_ALPHA);
            const int backdropNone = 1;  // DWMSBT_NONE
            DwmSetWindowAttribute(tray, 38 /*DWMWA_SYSTEMBACKDROP_TYPE*/, &backdropNone, sizeof(backdropNone));
            ApplyTaskbarAccentInProcess(tray, 4 /*ACCENT_ENABLE_ACRYLICBLURBEHIND*/, 0x00000000u);
        }
    }

    // 无损子类化 Shell_TrayWnd 旁路监听 WM_COPYDATA(dwData == 1) 捕获真实后台托盘图标
    EnsureTraySpySharedMem();
    if (g_msgTrayRelay == 0) {
        g_msgTrayRelay = RegisterWindowMessageW(lg::kTrayRelayMsgName);
    }
    if (g_msgShellHookTap == 0) {
        g_msgShellHookTap = RegisterWindowMessageW(L"SHELLHOOK");
    }
    if (g_msgTapDetach == 0) {
        g_msgTapDetach = RegisterWindowMessageW(L"Vellum_TaskbarTap_Detach");
    }
    if (g_subclassedTray != tray) {
        if (g_subclassedTray) {
            if (GetWindowThreadProcessId(g_subclassedTray, nullptr) == GetCurrentThreadId()) {
                RemoveWindowSubclass(g_subclassedTray, &TraySpySubclassProc, kTraySpySubclassId);
            } else if (g_msgTapDetach != 0) {
                DWORD_PTR res = 0;
                SendMessageTimeoutW(g_subclassedTray, g_msgTapDetach, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 500, &res);
            }
            g_subclassedTray = nullptr;
        }
        if (SetWindowSubclass(tray, &TraySpySubclassProc, kTraySpySubclassId, 0)) {
            g_subclassedTray = tray;
            const UINT msgCreated = RegisterWindowMessageW(L"TaskbarCreated");
            if (msgCreated != 0) {
                g_moduleRefCount.fetch_add(1, std::memory_order_relaxed);
                std::thread([msgCreated]() {
                    SendNotifyMessageW(HWND_BROADCAST, msgCreated, 0, 0);
                    Sleep(1500);
                    SendNotifyMessageW(HWND_BROADCAST, msgCreated, 0, 0);
                    g_moduleRefCount.fetch_sub(1, std::memory_order_acq_rel);
                }).detach();
            }
        }
    }
}

void RestoreTaskbarAppearance() {
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (g_subclassedTray) {
        // RemoveWindowSubclass 只能在创建 Shell_TrayWnd 的 UI 线程上调用，跨线程委派至 g_msgTapDetach 彻底杜绝竞态崩溃
        if (GetWindowThreadProcessId(g_subclassedTray, nullptr) == GetCurrentThreadId()) {
            RemoveWindowSubclass(g_subclassedTray, &TraySpySubclassProc, kTraySpySubclassId);
            g_subclassedTray = nullptr;
        } else if (g_msgTapDetach != 0 && IsWindow(g_subclassedTray)) {
            DWORD_PTR res = 0;
            SendMessageTimeoutW(g_subclassedTray, g_msgTapDetach, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 500, &res);
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_traySpyMtx);
        if (g_traySpyMem) {
            UnmapViewOfFile(g_traySpyMem);
            g_traySpyMem = nullptr;
        }
        if (g_traySpyMap) {
            CloseHandle(g_traySpyMap);
            g_traySpyMap = nullptr;
        }
    }
    if (!tray) {
        return;
    }
    ApplyTaskbarAccentInProcess(tray, 0 /*ACCENT_DISABLED*/, 0);
    const int backdropAuto = 0;  // DWMSBT_AUTO
    DwmSetWindowAttribute(tray, 38, &backdropAuto, sizeof(backdropAuto));
    const LONG_PTR exStyle = GetWindowLongPtrW(tray, GWL_EXSTYLE);
    if ((exStyle & WS_EX_LAYERED) != 0) {
        SetWindowLongPtrW(tray, GWL_EXSTYLE, exStyle & ~static_cast<LONG_PTR>(WS_EX_LAYERED));
    }
    WriteTapStatus("Appearance: restored");
}

struct HiddenUiEntry {
    InstanceHandle handle = 0;
    winrt::Windows::UI::Xaml::UIElement element{ nullptr };
};

void WriteTapStatus(const char* text) {
#ifdef _DEBUG
    PWSTR localAppData = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) && localAppData) {
        std::wstring dir = std::wstring(localAppData) + L"\\Vellum";
        CoTaskMemFree(localAppData);
        CreateDirectoryW(dir.c_str(), nullptr);
        std::wstring path = dir + L"\\tap_status.txt";
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        auto mode = std::ios::app;
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
            if (fad.nFileSizeHigh > 0 || fad.nFileSizeLow > 64u * 1024u) {
                mode = std::ios::trunc;
            }
        }
        std::ofstream ofs(path, mode);
        if (ofs.is_open()) {
            ofs << text << "\n";
        }
    }
#else
    (void)text;
#endif
}

class TaskbarTapSite final : public IObjectWithSite, public IVisualTreeServiceCallback2 {
public:
    TaskbarTapSite() {
        g_moduleRefCount.fetch_add(1, std::memory_order_relaxed);
    }

    ~TaskbarTapSite() {
        StopWatcherAndRestore();
        g_moduleRefCount.fetch_sub(1, std::memory_order_relaxed);
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }
        *ppvObject = nullptr;
        if (IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(IObjectWithSite))) {
            *ppvObject = static_cast<IObjectWithSite*>(this);
        } else if (IsEqualIID(riid, __uuidof(IVisualTreeServiceCallback)) ||
                   IsEqualIID(riid, __uuidof(IVisualTreeServiceCallback2))) {
            *ppvObject = static_cast<IVisualTreeServiceCallback2*>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(m_refCount.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        long count = m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (count == 0) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(count);
    }

    // IObjectWithSite
    HRESULT STDMETHODCALLTYPE SetSite(IUnknown* pUnkSite) override {
        if (!pUnkSite) {
            StopWatcherAndRestore();
            std::lock_guard<std::mutex> lock(m_mutex);
            m_site.Reset();
            m_vts.Reset();
            m_xamlDiag.Reset();
            return S_OK;
        }

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_site = pUnkSite;
            m_vts.Reset();
            m_xamlDiag.Reset();
            pUnkSite->QueryInterface(IID_PPV_ARGS(&m_vts));
            pUnkSite->QueryInterface(IID_PPV_ARGS(&m_xamlDiag));
            m_restored.store(false, std::memory_order_release);
        }

        if (m_vts) {
            WriteTapStatus("SetSite: attached");
            // 先立即建立 TraySpy 共享内存与子类化，再异步/延后挂接视觉树回调，
            // 绝不在 SetSite 内同步死等 AdviseVisualTreeChange 导致 explorer.exe 卡死
            ApplyTaskbarAppearance();
            StartWatcherThread();
            Microsoft::WRL::ComPtr<IVisualTreeService3> vtsCopy = m_vts;
            Microsoft::WRL::ComPtr<TaskbarTapSite> selfRef(this);
            g_moduleRefCount.fetch_add(1, std::memory_order_relaxed);
            std::thread([vtsCopy, selfRef]() {
                Sleep(150);
                if (!selfRef->m_restored.load(std::memory_order_acquire)) {
                    vtsCopy->AdviseVisualTreeChange(selfRef.Get());
                }
                g_moduleRefCount.fetch_sub(1, std::memory_order_acq_rel);
            }).detach();
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetSite(REFIID riid, void** ppvSite) override {
        if (!ppvSite) {
            return E_POINTER;
        }
        *ppvSite = nullptr;
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_site) {
            return E_FAIL;
        }
        return m_site->QueryInterface(riid, ppvSite);
    }

    // IVisualTreeServiceCallback（在 XAML UI 线程上触发，可直接调用 UIElement::Opacity）
    HRESULT STDMETHODCALLTYPE OnVisualTreeChange(
        ParentChildRelation /*relation*/,
        VisualElement element,
        VisualMutationType mutationType) override {
        if (m_restored.load(std::memory_order_acquire)) {
            return S_OK;
        }

        if (mutationType == Add) {
            // 把任务栏实际的 XAML 元素名转储出来，用来确定背景层到底叫什么
            static int dumpLeft = 140;
            if (dumpLeft > 0 && element.Name) {
                --dumpLeft;
                char buf[256]{};
                WideCharToMultiByte(CP_UTF8, 0, element.Name, -1, buf, sizeof(buf) - 1, nullptr, nullptr);
                WriteTapStatus(buf);
            }
            if (IsTargetTaskbarBackground(element.Name)) {
                HideElement(element.Handle);
            }
            // Win11 在切桌面/开关应用时会重建任务栏的 XAML 树，
            // 重建后之前设的透明策略会被系统丢掉（表现就是"桌面上任务栏又变白"）。
            // 每次有元素新增就补一次，成本只有一次属性写入。
            ApplyTaskbarAppearance();
        } else if (mutationType == Remove) {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (auto it = m_hidden.begin(); it != m_hidden.end(); ++it) {
                if (it->handle == element.Handle) {
                    m_hidden.erase(it);
                    break;
                }
            }
        }
        return S_OK;
    }

    // IVisualTreeServiceCallback2
    HRESULT STDMETHODCALLTYPE OnElementStateChanged(
        InstanceHandle /*element*/,
        VisualElementState /*elementState*/,
        LPCWSTR /*context*/) override {
        return S_OK;
    }

private:
    static bool IsTargetTaskbarBackground(const BSTR name) {
        if (!name) {
            return false;
        }
        return wcscmp(name, L"BackgroundFill") == 0 ||
               wcscmp(name, L"BackgroundStroke") == 0 ||
               wcscmp(name, L"TaskbarBackground") == 0 ||
               wcscmp(name, L"AcrylicBackdrop") == 0;
    }

    void HideElement(InstanceHandle handle) {
        Microsoft::WRL::ComPtr<IXamlDiagnostics> diag;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            diag = m_xamlDiag;
        }
        if (!diag || handle == 0) {
            return;
        }

        Microsoft::WRL::ComPtr<IInspectable> rawInsp;
        if (FAILED(diag->GetIInspectableFromHandle(handle, &rawInsp)) || !rawInsp) {
            return;
        }

        try {
            winrt::Windows::Foundation::IInspectable wfInsp{ rawInsp.Get(), winrt::take_ownership_from_abi };
            rawInsp.Detach();
            if (auto ui = wfInsp.try_as<winrt::Windows::UI::Xaml::UIElement>()) {
                ui.Opacity(0.0);
                std::lock_guard<std::mutex> lock(m_mutex);
                bool exists = false;
                for (const auto& item : m_hidden) {
                    if (item.handle == handle) {
                        exists = true;
                        break;
                    }
                }
                if (!exists) {
                    m_hidden.push_back(HiddenUiEntry{ handle, ui });
                    WriteTapStatus("HideElement: Opacity=0 OK");
                }
            }
        } catch (...) {
        }
    }

    void RestoreAllElements() {
        if (m_restored.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        RestoreTaskbarAppearance();

        Microsoft::WRL::ComPtr<IVisualTreeService3> vts;
        std::vector<HiddenUiEntry> toRestore;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            vts = m_vts;
            toRestore.swap(m_hidden);
        }

        for (auto& item : toRestore) {
            try {
                if (item.element) {
                    auto ui = item.element;
                    if (auto disp = ui.Dispatcher()) {
                        disp.RunAsync(
                            winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
                            [ui]() {
                                try {
                                    ui.Opacity(1.0);
                                } catch (...) {
                                }
                            });
                    } else {
                        ui.Opacity(1.0);
                    }
                }
            } catch (...) {
            }
        }

        if (vts) {
            vts->UnadviseVisualTreeChange(this);
        }
    }

    void StartWatcherThread() {
        if (m_watcherThread) {
            return;
        }
        AddRef();
        m_watcherThread = CreateThread(nullptr, 0, &TaskbarTapSite::WatcherProc, this, 0, nullptr);
        if (!m_watcherThread) {
            Release();
        }
    }

    void StopWatcherAndRestore() {
        RestoreAllElements();
        if (m_watcherThread) {
            HANDLE hEvt = OpenEventW(EVENT_MODIFY_STATE, FALSE, kRestoreEventName);
            if (hEvt) {
                SetEvent(hEvt);
                CloseHandle(hEvt);
            }
            if (GetCurrentThreadId() != GetThreadId(m_watcherThread)) {
                WaitForSingleObject(m_watcherThread, 1000);
            }
            CloseHandle(m_watcherThread);
            m_watcherThread = nullptr;
        }
    }

    static DWORD WINAPI WatcherProc(LPVOID param) {
        auto* self = static_cast<TaskbarTapSite*>(param);
        HANDLE hRestore = OpenEventW(SYNCHRONIZE, FALSE, kRestoreEventName);
        if (!hRestore) {
            hRestore = CreateEventW(nullptr, TRUE, FALSE, kRestoreEventName);
        }
        HANDLE hParent = nullptr;
        if (HWND bgHwnd = FindWindowW(L"LiquidGlassTaskbarGlassBg", nullptr)) {
            DWORD parentPid = 0;
            GetWindowThreadProcessId(bgHwnd, &parentPid);
            if (parentPid != 0 && parentPid != GetCurrentProcessId()) {
                hParent = OpenProcess(SYNCHRONIZE, FALSE, parentPid);
            }
        }
        HANDLE handles[2]{};
        DWORD count = 0;
        if (hRestore) handles[count++] = hRestore;
        if (hParent) handles[count++] = hParent;
        if (count > 0) {
            WaitForMultipleObjects(count, handles, FALSE, INFINITE);
        }
        if (hRestore) CloseHandle(hRestore);
        if (hParent) CloseHandle(hParent);
        self->RestoreAllElements();
        self->Release();
        return 0;
    }

    std::atomic<long> m_refCount{ 1 };
    std::atomic<bool> m_restored{ false };
    std::mutex m_mutex;
    Microsoft::WRL::ComPtr<IUnknown> m_site;
    Microsoft::WRL::ComPtr<IVisualTreeService3> m_vts;
    Microsoft::WRL::ComPtr<IXamlDiagnostics> m_xamlDiag;
    std::vector<HiddenUiEntry> m_hidden;
    HANDLE m_watcherThread = nullptr;
};

class TaskbarTapFactory final : public IClassFactory {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }
        *ppvObject = nullptr;
        if (IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(IClassFactory))) {
            *ppvObject = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(m_refCount.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        long count = m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (count == 0) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(count);
    }

    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppvObject) override {
        if (pUnkOuter) {
            return CLASS_E_NOAGGREGATION;
        }
        auto* site = new (std::nothrow) TaskbarTapSite();
        if (!site) {
            return E_OUTOFMEMORY;
        }
        HRESULT hr = site->QueryInterface(riid, ppvObject);
        site->Release();
        return hr;
    }

    HRESULT STDMETHODCALLTYPE LockServer(BOOL fLock) override {
        if (fLock) {
            g_moduleRefCount.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_moduleRefCount.fetch_sub(1, std::memory_order_relaxed);
        }
        return S_OK;
    }

private:
    std::atomic<long> m_refCount{ 1 };
};

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID /*lpvReserved*/) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinstDLL);
    }
    return TRUE;
}

extern "C" HRESULT STDAPICALLTYPE DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (!IsEqualCLSID(rclsid, kTaskbarTapClsid)) {
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    auto* factory = new (std::nothrow) TaskbarTapFactory();
    if (!factory) {
        return E_OUTOFMEMORY;
    }
    HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

extern "C" HRESULT STDAPICALLTYPE DllCanUnloadNow() {
    return g_moduleRefCount.load(std::memory_order_acquire) == 0 ? S_OK : S_FALSE;
}
