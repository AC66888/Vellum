#pragma once

#include "modules/statusbar/StatusBarModule.h"
#include "modules/statusbar/TraySpyProtocol.h"
#include "core/AppContext.h"
#include "core/AppPaths.h"
#include "core/ClickAuditLog.h"
#include "core/DesktopHelper.h"
#include "core/GlassBackdrop.h"
#include "core/WorkerPool.h"

#include <UIAutomation.h>
#include <dwmapi.h>
#include <imm.h>
#include <propkey.h>
#include <propsys.h>
#include <shellapi.h>
#include <windowsx.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <shellscalingapi.h>
#include <tlhelp32.h>
#pragma comment(lib, "Shcore.lib")
#pragma comment(lib, "OleAut32.lib")
#pragma comment(lib, "Imm32.lib")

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

namespace lg::statusbar_internal {

inline constexpr wchar_t kTaskbarGlassBgClass[] = L"LiquidGlassTaskbarGlassBg";
inline constexpr wchar_t kRestoreEventName[] = L"Local\\LiquidGlass_TaskbarTap_Restore_Event";

inline constexpr CLSID kTaskbarTapClsid = {
    0x8f4d2a19, 0x6c3e, 0x4b8f, { 0x9a, 0x21, 0x7e, 0x5c, 0x4d, 0x1b, 0x3f, 0x09 }
};

using InitializeXamlDiagnosticsExFn = HRESULT(WINAPI*)(
    LPCWSTR endPointName,
    DWORD pid,
    LPCWSTR wszDllXamlDiagnostics,
    LPCWSTR wszTAPDllName,
    CLSID tapClsid,
    LPCWSTR wszInitializationData);

// 跨编译单元共享的瞬态钩子宿主指针（由主 UI 线程独占读写）
inline StatusBarModule* g_activePopupHookOwner = nullptr;
inline HWND g_activePopupHwnd = nullptr;
inline HWND g_activePopupGlassHwnd = nullptr;
inline HWND g_fullscreenHookGlassHwnd = nullptr;
inline HWND g_fullscreenHookPreviewHwnd = nullptr;

inline void ApplyFramelessDwmAttributes(HWND hwnd) {
    if (!hwnd) {
        return;
    }
    const COLORREF noBorder = 0xFFFFFFFEu; // DWMWA_COLOR_NONE
    DwmSetWindowAttribute(hwnd, 34 /*DWMWA_BORDER_COLOR*/, &noBorder, sizeof(noBorder));
    const DWORD noRound = 1u; // DWMWCP_DONOTROUND
    DwmSetWindowAttribute(hwnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &noRound, sizeof(noRound));
}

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

inline void ClearTaskbarBackdrop(HWND hwnd) {
    if (!hwnd) {
        return;
    }
    const int backdropNone = 1; // DWMSBT_NONE
    DwmSetWindowAttribute(hwnd, 38 /*DWMWA_SYSTEMBACKDROP_TYPE*/, &backdropNone, sizeof(backdropNone));
}

inline void SetTaskbarAccent(HWND hwnd, int accentState, DWORD gradientColor, int accentFlags) {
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

struct BarWindowGroup {
    std::wstring groupKey;
    std::wstring exeLower;
    std::wstring fullPath;
    std::wstring relaunchIcon;
    bool isDedicatedPwa = false;
    HICON pwaIconCopy = nullptr;
    std::vector<HWND> windows;
};

struct BarEnumState {
    std::vector<std::wstring> orderedKeys;
    std::unordered_map<std::wstring, BarWindowGroup> groups;
};

bool IsBarAppWindow(HWND hwnd);
bool GetBarProcessInfo(HWND hwnd, std::wstring& outFullPath, std::wstring& outExeLower);
bool IsBarIgnoredExe(const std::wstring& exeLower);
void ReadWindowAppIdentity(HWND hwnd, std::wstring& outAumidLower, std::wstring& outRelaunchIcon);
bool IsDedicatedPwaAppId(const std::wstring& aumidLower, const std::wstring& exeLower);
Microsoft::WRL::ComPtr<ID2D1Bitmap1> ExtractIconForWindowGroup(
    ID2D1DeviceContext* d2d,
    IWICImagingFactory* wic,
    IconCache& icons,
    HWND sampleHwnd,
    const std::wstring& relaunchIcon,
    const std::wstring& fullPath,
    bool preferWindowIcon);
BOOL CALLBACK EnumBarAppsProc(HWND hwnd, LPARAM lParam);
void AppendUserPinnedTaskbar(std::vector<DockAppItem>& out, HWND notifyHwnd);
std::wstring PrepareLiveTapDllPath();
bool IsNativeContextMenuOpen();
bool IsSystemClutterTrayExe(const std::wstring& exeLower);
bool IsSystemClutterTrayName(const std::wstring& name);
void BroadcastTaskbarCreatedToAllWindows();

} // namespace lg::statusbar_internal
