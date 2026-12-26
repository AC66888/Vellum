#include "modules/settings/SettingsWindow.h"
#include "core/AppContext.h"
#include "core/AppPaths.h"
#include "core/DesktopHelper.h"
#include "core/GlassBackdrop.h"
#include "modules/dock/DockModule.h"
#include "modules/statusbar/StatusBarModule.h"
#include "modules/wallpaper/WallpaperModule.h"
#include "modules/widgets/WidgetManager.h"

#include <commdlg.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <tuple>
#include <vector>

namespace lg {

namespace {
constexpr wchar_t kSettingsOverlayClass[] = L"LiquidGlassSettingsOverlay";
constexpr wchar_t kSettingsBackdropClass[] = L"LiquidGlassSettingsBackdrop";

enum WINDOWCOMPOSITIONATTRIB {
    WCA_ACCENT_POLICY = 19
};

enum ACCENT_STATE {
    ACCENT_ENABLE_ACRYLICBLURBEHIND = 4
};

struct ACCENT_POLICY {
    int AccentState;
    int AccentFlags;
    DWORD GradientColor;
    int AnimationId;
};

struct WINDOWCOMPOSITIONATTRIBDATA {
    WINDOWCOMPOSITIONATTRIB Attrib;
    PVOID pvData;
    SIZE_T cbData;
};

using SetWindowCompositionAttributeFn = BOOL(WINAPI*)(HWND, WINDOWCOMPOSITIONATTRIBDATA*);

bool PtInRectF(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

constexpr D2D1_RECT_F kCloseBtn = { 676.0f, 14.0f, 704.0f, 42.0f };
constexpr D2D1_RECT_F kTitleBar = { 0.0f, 0.0f, 670.0f, 52.0f };

enum class CtrlKind { CardHeader, Toggle, Slider, Button, SegmentedRow };

struct SettingCtrl {
    CtrlKind kind = CtrlKind::Toggle;
    int id = 0; // unique action or slider id
    D2D1_RECT_F rect{};
    D2D1_RECT_F sliderRect{};
    std::wstring label;
    std::wstring subLabel;
    std::wstring valueText;
    bool checked = false;
    bool accent = false;
    float ratio = 0.0f;
};

struct SegBtn {
    int id = 0;
    D2D1_RECT_F rect{};
    std::wstring label;
    bool active = false;
};

// Action IDs
enum ActionId : int {
    kActNone = 0,
    kActSwDock,
    kActSwStatusBar,
    kActSwUnifiedBar,
    kActSwBulge,
    kActSwExcludeCapture,
    kActSwWinKeyLucent,
    kActSwReserveWorkArea,
    kActSwHideSecondaryTaskbars,
    kActSwClock,
    kActSwMusic,
    kActSwLyric,
    kActSwWall,
    kActSwHideTaskbar,
    kActSwAutoStart,
    kActSwLyrics,
    kActSwNcmCdpSync,
    kActThemeFrost,
    kActThemeDeepTeal,
    kActThemeObsidian,
    kActThemeSand,
    kActThemeClear,
    kActHkLauncherAltSpace,
    kActHkLauncherCtrlSpace,
    kActHkLauncherWinShiftSpace,
    kActHkLauncherOff,
    kActHkDockWinInsert,
    kActHkDockAltD,
    kActHkDockOff,
    kActHkTunerCtrlShiftG,
    kActHkTunerOff,
    kActBtnEdgeBottom,
    kActBtnEdgeTop,
    kActBtnEdgeLeft,
    kActBtnEdgeRight,
    kActBtnPosCenter,
    kActBtnPosStart,
    kActBtnPosEnd,
    kActBtnSaveDockLayout,
    kActBtnPickWall,
    kActBtnFitFill,
    kActBtnFitContain,
    kActBtnFitCenter,
    kActBtnRestoreWall,
    kActBtnExport,
    kActBtnImport,
    kActBtnOpenDataDir,
    kActBtnRestoreTaskbar
};

constexpr int kTabCount = 6;

constexpr const wchar_t* kTabNames[kTabCount] = {
    L"常规与外观",
    L"底栏与系统",
    L"Dock 栏",
    L"桌面小组件",
    L"壁纸引擎",
    L"热键与备份"
};

constexpr const wchar_t* kTabIcons[kTabCount] = {
    L"\uE790", // Color / Theme
    L"\uE713", // Settings / Taskbar
    L"\uE737", // Dock / Apps
    L"\uE706", // Widgets
    L"\uEB9F", // Photo / Wallpaper
    L"\uE765"  // Keyboard / Backup
};

std::wstring FormatHotkeyStatusLabel(const wchar_t* base, int status) {
    if (status == 1) return std::wstring(base) + L"（已生效）";
    if (status == 2) return std::wstring(base) + L"（冲突，建议改键）";
    return std::wstring(base) + L"（已禁用）";
}

D2D1_RECT_F GetTabRect(int idx) {
    const float y = 78.0f + static_cast<float>(idx) * 40.0f;
    return D2D1::RectF(14.0f, y, 176.0f, y + 34.0f);
}

struct TabLayout {
    std::vector<D2D1_RECT_F> cards;
    std::vector<float> rowDividers;
    std::vector<D2D1_RECT_F> segContainers;
    std::vector<SettingCtrl> ctrls;
    std::vector<SegBtn> segs;
    float contentHeight = 0.0f;
};

TabLayout BuildTabLayout(
    int tab,
    const AppContext& ctx,
    const AppConfig& cfg,
    const SettingsWindow::ModuleRefs& refs)
{
    TabLayout out;
    const float left = 210.0f;
    const float right = 700.0f;
    const float contentTop = 64.0f;
    float y = contentTop;
    int cardRowIdx = 0;

    auto beginCard = [&](const wchar_t* title, float& cardStartY) {
        SettingCtrl hdr;
        hdr.kind = CtrlKind::CardHeader;
        hdr.rect = D2D1::RectF(left + 4.0f, y, right - 4.0f, y + 22.0f);
        hdr.label = title;
        out.ctrls.push_back(std::move(hdr));
        y += 26.0f;
        cardStartY = y;
        cardRowIdx = 0;
        y += 6.0f;
    };

    auto endCard = [&](float cardStartY) {
        y += 4.0f;
        out.cards.push_back(D2D1::RectF(left, cardStartY, right, y));
        y += 16.0f;
    };

    auto maybeDivider = [&]() {
        if (cardRowIdx > 0) {
            out.rowDividers.push_back(y - 2.0f);
        }
        ++cardRowIdx;
    };

    auto addToggle = [&](int id, const wchar_t* label, const wchar_t* sub, bool on) {
        maybeDivider();
        const float rowH = (sub && *sub) ? 48.0f : 40.0f;
        SettingCtrl c;
        c.kind = CtrlKind::Toggle;
        c.id = id;
        c.rect = D2D1::RectF(left + 12.0f, y, right - 12.0f, y + rowH);
        c.label = label;
        if (sub) {
            c.subLabel = sub;
        }
        c.checked = on;
        out.ctrls.push_back(std::move(c));
        y += rowH + 4.0f;
    };

    auto addSlider = [&](int sliderId, const wchar_t* label, float ratio, const std::wstring& valTxt) {
        maybeDivider();
        SettingCtrl c;
        c.kind = CtrlKind::Slider;
        c.id = sliderId;
        c.rect = D2D1::RectF(left + 12.0f, y, right - 12.0f, y + 38.0f);
        c.sliderRect = D2D1::RectF(left + 136.0f, y + 7.0f, right - 78.0f, y + 31.0f);
        c.label = label;
        c.ratio = std::clamp(ratio, 0.0f, 1.0f);
        c.valueText = valTxt;
        out.ctrls.push_back(std::move(c));
        y += 42.0f;
    };

    auto addButton = [&](int id, const std::wstring& label, bool accent = false) {
        maybeDivider();
        SettingCtrl c;
        c.kind = CtrlKind::Button;
        c.id = id;
        c.rect = D2D1::RectF(left + 12.0f, y + 2.0f, right - 12.0f, y + 36.0f);
        c.label = label;
        c.accent = accent;
        out.ctrls.push_back(std::move(c));
        y += 42.0f;
    };

    auto addSegRow = [&](const wchar_t* label, const std::vector<std::tuple<int, std::wstring, bool>>& items) {
        maybeDivider();
        SettingCtrl hdr;
        hdr.kind = CtrlKind::SegmentedRow;
        hdr.rect = D2D1::RectF(left + 12.0f, y, left + 128.0f, y + 36.0f);
        hdr.label = label;
        out.ctrls.push_back(std::move(hdr));

        const float segLeft = left + 136.0f;
        const float segRight = right - 12.0f;
        out.segContainers.push_back(D2D1::RectF(segLeft, y + 3.0f, segRight, y + 33.0f));
        const float pad = 3.0f;
        const float n = static_cast<float>(items.size());
        const float btnW = (segRight - segLeft - pad * 2.0f) / std::max(1.0f, n);
        for (size_t i = 0; i < items.size(); ++i) {
            SegBtn b;
            b.id = std::get<0>(items[i]);
            b.label = std::get<1>(items[i]);
            b.active = std::get<2>(items[i]);
            const float bx = segLeft + pad + static_cast<float>(i) * btnW;
            b.rect = D2D1::RectF(bx, y + 5.0f, bx + btnW, y + 31.0f);
            out.segs.push_back(std::move(b));
        }
        y += 42.0f;
    };

    wchar_t buf[64]{};
    float cardY = 0.0f;

    if (tab == 0) {
        beginCard(L"全局外观与材质主题", cardY);
        addSegRow(L"主题色板", {
            { kActThemeFrost,    L"霜雪", cfg.themePreset == "frost" },
            { kActThemeDeepTeal, L"深青", cfg.themePreset == "deep_teal" },
            { kActThemeObsidian, L"曜黑", cfg.themePreset == "obsidian" },
            { kActThemeSand,     L"暖沙", cfg.themePreset == "sand" },
            { kActThemeClear,    L"澄透", cfg.themePreset == "clear" }
        });
        addToggle(kActSwUnifiedBar, L"单条融合胶囊底栏", L"统一集成应用、搜索、媒体卡片与 Duo 快捷区", cfg.unifiedBarMode);
        addToggle(kActSwBulge, L"悬停局部凸起折射", L"HLSL 曲面液态玻璃放大透镜与边缘色散", cfg.bulgeEffect);
        addToggle(kActSwExcludeCapture, L"录屏与截屏中隐藏 Vellum", L"启用 WDA_EXCLUDEFROMCAPTURE，屏幕共享时不暴露底栏与浮窗", cfg.excludeFromCapture);
        endCard(cardY);

        beginCard(L"启动与按键行为", cardY);
        addToggle(kActSwAutoStart, L"开机自启", L"登录 Windows 后静默启动 Vellum（自动清理旧 LiquidGlass 项）", DesktopHelper::IsAutoStartEnabled());
        addToggle(kActSwWinKeyLucent, L"单按 Win 键优先呼出启动台", L"再按一次放行系统开始菜单；关闭则与原生 Win 键零冲突", cfg.winKeyLucentFirst);
        endCard(cardY);
    } else if (tab == 1) {
        beginCard(L"底栏与任务栏接管", cardY);
        addToggle(kActSwStatusBar, L"启用液态玻璃底栏", L"关闭即销毁底栏窗口与 GPU 渲染资源", refs.statusBar ? refs.statusBar->IsEnabled() : cfg.statusBarEnabled);
        addToggle(kActSwHideTaskbar, L"隐藏原版 Windows 主屏任务栏", L"配备外部看门狗守卫，退出或异常强杀均自动恢复", cfg.hideSystemTaskbar);
        addToggle(kActSwReserveWorkArea, L"为最大化窗口保留底栏安全边距", L"防止最大化窗口底部状态栏与输入框被底栏遮挡", cfg.reserveBarWorkArea);
        addToggle(kActSwHideSecondaryTaskbars, L"同时隐藏副屏原生任务栏", L"默认关闭：多显示器副屏保留 Windows 原生任务栏", cfg.hideSecondaryTaskbars);
        addButton(kActBtnRestoreTaskbar, L"强制恢复系统任务栏与工作区（急救）", false);
        endCard(cardY);
    } else if (tab == 2) {
        beginCard(L"Dock 布局与位置", cardY);
        addToggle(kActSwDock, L"启用悬浮 Dock", L"支持拖拽重排、PWA 独立图标归类与窗口预览", refs.dock ? refs.dock->IsEnabled() : cfg.dockEnabled);
        const int edge = std::clamp(cfg.dockEdge, 0, 3);
        addSegRow(L"停靠边缘", {
            { kActBtnEdgeBottom, L"底部", edge == 0 },
            { kActBtnEdgeTop, L"顶部", edge == 1 },
            { kActBtnEdgeLeft, L"左侧", edge == 2 },
            { kActBtnEdgeRight, L"右侧", edge == 3 }
        });
        const int mode = std::clamp(cfg.dockPositionMode, 0, 2);
        addSegRow(L"对齐方式", {
            { kActBtnPosCenter, L"居中", mode == 0 },
            { kActBtnPosStart, L"起始", mode == 1 },
            { kActBtnPosEnd, L"末端", mode == 2 }
        });
        addButton(kActBtnSaveDockLayout, L"保存 Dock 布局到配置文件", true);
        endCard(cardY);

        beginCard(L"Dock 外观参数（拖动实时生效）", cardY);
        swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.dockOpacity * 100.0f)));
        addSlider(1, L"背景不透明度", (cfg.dockOpacity - 0.35f) / 0.65f, buf);
        swprintf_s(buf, L"%.0f px", cfg.iconSize);
        addSlider(3, L"图标大小", (cfg.iconSize - 36.0f) / 28.0f, buf);
        swprintf_s(buf, L"%.0f px", cfg.dockCornerRadius);
        addSlider(2, L"胶囊圆角", (cfg.dockCornerRadius - 8.0f) / 20.0f, buf);
        swprintf_s(buf, L"%.2fx", cfg.maxScale);
        addSlider(4, L"悬停放大倍率", (cfg.maxScale - 1.15f) / 0.60f, buf);
        swprintf_s(buf, L"%.0f px", cfg.dockIconSpacing);
        addSlider(5, L"图标间距", (cfg.dockIconSpacing - 4.0f) / 20.0f, buf);
        swprintf_s(buf, L"%.1fx", cfg.dockReach);
        addSlider(6, L"鱼眼波及范围", (cfg.dockReach - 1.6f) / 2.4f, buf);
        swprintf_s(buf, L"%.0f%%", cfg.dockPositionOffset);
        addSlider(7, L"位置偏移", cfg.dockPositionOffset / 50.0f, buf);
        swprintf_s(buf, L"%.0f%%", cfg.dockReflectionRatio);
        addSlider(8, L"玻璃倒影强度", cfg.dockReflectionRatio / 100.0f, buf);
        endCard(cardY);
    } else if (tab == 3) {
        beginCard(L"桌面小组件（关闭即销毁窗口与显存）", cardY);
        addToggle(kActSwClock, L"桌面时钟与天气小组件", L"贴桌面壁纸层显示；天气请求 Open-Meteo 接口", refs.widgets ? refs.widgets->IsWidgetEnabled(WidgetManager::WidgetId::Clock) : cfg.clockWidget.enabled);
        addToggle(kActSwMusic, L"桌面音乐小组件", L"原生 SMTC 媒体控制与专辑封面显示", refs.widgets ? refs.widgets->IsWidgetEnabled(WidgetManager::WidgetId::Music) : cfg.musicWidget.enabled);
        addToggle(kActSwLyric, L"桌面滚动歌词小组件", L"5 行级联动态扫光歌词浮层，可拖拽定位", refs.widgets ? refs.widgets->IsWidgetEnabled(WidgetManager::WidgetId::Lyric) : cfg.lyricWidget.enabled);
        endCard(cardY);

        beginCard(L"媒体与外联选项", cardY);
        addToggle(kActSwLyrics, L"在线歌词匹配（外联 music.163.com）", L"为音乐与歌词小组件拉取 LRC 歌词并缓存至本地", cfg.onlineLyricsEnabled);
        addToggle(kActSwNcmCdpSync, L"网易云 9222 毫秒级进度同步（高级）", L"默认关闭；开启将向 cloudmusic.exe 传 --remote-debugging-port=9222", cfg.enableNcmCdpSync);
        endCard(cardY);
    } else if (tab == 4) {
        std::wstring wpInfo = cfg.wallpaper.path.empty()
            ? L"当前：系统默认壁纸"
            : (L"当前：" + std::filesystem::path(cfg.wallpaper.path).filename().wstring());
        beginCard(L"原生壁纸引擎", cardY);
        addToggle(kActSwWall, L"启用壁纸引擎", wpInfo.c_str(), refs.wallpaper ? refs.wallpaper->IsEnabled() : cfg.wallpaper.enabled);
        addButton(kActBtnPickWall, L"选择静态图片或动态视频壁纸...", true);
        addSegRow(L"画面填充", {
            { kActBtnFitFill, L"填充", cfg.wallpaper.fitMode == 0 },
            { kActBtnFitContain, L"适应", cfg.wallpaper.fitMode == 1 },
            { kActBtnFitCenter, L"居中", cfg.wallpaper.fitMode == 2 }
        });
        addButton(kActBtnRestoreWall, L"还原系统原壁纸并释放显存", false);
        endCard(cardY);
    } else {
        const std::wstring hk0Title = FormatHotkeyStatusLabel(L"启动台热键", ctx.HotkeyStatus(0));
        const std::wstring hk1Title = FormatHotkeyStatusLabel(L"Dock 召出热键", ctx.HotkeyStatus(1));
        const std::wstring hk2Title = FormatHotkeyStatusLabel(L"玻璃调参浮层", ctx.HotkeyStatus(2));
        beginCard(L"全局快捷键（冲突自动提示，可随时关闭）", cardY);
        addSegRow(hk0Title.c_str(), {
            { kActHkLauncherAltSpace,      L"Alt+Space",  cfg.hotkeyLauncher == "alt+space" },
            { kActHkLauncherCtrlSpace,     L"Ctrl+Space", cfg.hotkeyLauncher == "ctrl+space" },
            { kActHkLauncherWinShiftSpace, L"Win+Shift",  cfg.hotkeyLauncher == "win+shift+space" },
            { kActHkLauncherOff,           L"禁用",       cfg.hotkeyLauncher == "off" }
        });
        addSegRow(hk1Title.c_str(), {
            { kActHkDockWinInsert, L"Win+Ins", cfg.hotkeyDock == "win+insert" },
            { kActHkDockAltD,      L"Alt+D",   cfg.hotkeyDock == "alt+d" },
            { kActHkDockOff,       L"禁用",    cfg.hotkeyDock == "off" }
        });
        addSegRow(hk2Title.c_str(), {
            { kActHkTunerCtrlShiftG, L"Ctrl+Shift+G", cfg.hotkeyGlassTuner == "ctrl+shift+g" },
            { kActHkTunerOff,        L"禁用",         cfg.hotkeyGlassTuner == "off" }
        });
        endCard(cardY);

        beginCard(L"配置预设备份与数据目录", cardY);
        addButton(kActBtnExport, L"导出配置预设到 JSON 文件...", true);
        addButton(kActBtnImport, L"从 JSON 文件导入配置预设...", false);
        addButton(kActBtnOpenDataDir, L"打开配置与日志数据目录", false);
        endCard(cardY);
    }

    out.contentHeight = y - contentTop;
    return out;
}

} // namespace

SettingsWindow::~SettingsWindow() {
    Shutdown();
}

bool SettingsWindow::Init(AppContext& ctx) {
    m_ctx = &ctx;
    m_isLightTheme = ctx.IsLightTheme();
    return true;
}

void SettingsWindow::Shutdown() {
    CloseNow();
    m_ctx = nullptr;
}

void SettingsWindow::Toggle() {
    if (m_isOpen) {
        CloseNow();
    } else {
        OpenWindow();
    }
}

bool SettingsWindow::OpenWindow() {
    if (!m_ctx) {
        return false;
    }
    if (m_isOpen && m_overlayHwnd) {
        SetForegroundWindow(m_overlayHwnd);
        return true;
    }

    m_isLightTheme = m_ctx->IsLightTheme();
    m_statusMsg.clear();
    HINSTANCE hInst = m_ctx->Instance();

    WNDCLASSEXW wcOverlay{};
    wcOverlay.cbSize = sizeof(wcOverlay);
    wcOverlay.lpfnWndProc = &SettingsWindow::OverlayWndProc;
    wcOverlay.hInstance = hInst;
    wcOverlay.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wcOverlay.lpszClassName = kSettingsOverlayClass;
    RegisterClassExW(&wcOverlay);

    WNDCLASSEXW wcBackdrop{};
    wcBackdrop.cbSize = sizeof(wcBackdrop);
    wcBackdrop.lpfnWndProc = &SettingsWindow::BackdropWndProc;
    wcBackdrop.hInstance = hInst;
    wcBackdrop.lpszClassName = kSettingsBackdropClass;
    RegisterClassExW(&wcBackdrop);

    m_overlayHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_APPWINDOW,
        kSettingsOverlayClass,
        L"Vellum 设置中心",
        WS_POPUP,
        0, 0, 100, 100,
        nullptr,
        nullptr,
        hInst,
        this);
    if (!m_overlayHwnd) {
        CloseNow();
        return false;
    }

    const COLORREF noBorder = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(m_overlayHwnd, DWMWA_BORDER_COLOR, &noBorder, sizeof(noBorder));
    const DWM_WINDOW_CORNER_PREFERENCE noRound = DWMWCP_DONOTROUND;
    DwmSetWindowAttribute(m_overlayHwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &noRound, sizeof(noRound));

    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);

    m_dpiScale = static_cast<float>(GetDpiForWindow(m_overlayHwnd)) / 96.0f;
    m_widthPx = static_cast<int>(std::lround(kWinW * m_dpiScale));
    m_heightPx = static_cast<int>(std::lround(kWinH * m_dpiScale));
    m_posX = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - m_widthPx) / 2;
    m_posY = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - m_heightPx) / 2;

    if (!CreateRenderResources() || !CreateTextFormats()) {
        CloseNow();
        return false;
    }

    m_isOpen = true;
    SyncBounds();
    ShowWindow(m_overlayHwnd, SW_SHOW);
    SetForegroundWindow(m_overlayHwnd);
    RenderNow();
    return true;
}

void SettingsWindow::CloseNow() {
    m_fluentFmt.Reset();
    m_centerFmt.Reset();
    m_labelFmt.Reset();
    m_secFmt.Reset();
    m_headerFmt.Reset();
    ReleaseRenderResources();

    if (m_overlayHwnd) {
        DestroyWindow(m_overlayHwnd);
        m_overlayHwnd = nullptr;
    }
    if (m_backdropHwnd) {
        DestroyWindow(m_backdropHwnd);
        m_backdropHwnd = nullptr;
    }

    bool wasOpen = m_isOpen;
    m_isOpen = false;
    m_draggingWindow = false;
    m_draggingSlider = 0;

    if (wasOpen && m_ctx) {
        m_ctx->TrimProcessMemory();
    }
}

bool SettingsWindow::CreateRenderResources() {
    ReleaseRenderResources();
    if (!m_ctx || !m_overlayHwnd) {
        return false;
    }
    auto& g = m_ctx->Graphics();
    if (!g.CreateD2DDeviceContext(m_d2dContext) ||
        !g.CreateSwapChainForComposition(static_cast<UINT>(m_widthPx), static_cast<UINT>(m_heightPx), m_swapChain) ||
        !BindBackBuffer()) {
        return false;
    }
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

void SettingsWindow::ReleaseRenderResources() {
    if (m_d2dContext) {
        m_d2dContext->SetTarget(nullptr);
    }
    m_targetBitmap.Reset();
    m_dcompVisual.Reset();
    m_dcompTarget.Reset();
    m_swapChain.Reset();
    m_d2dContext.Reset();
}

bool SettingsWindow::BindBackBuffer() {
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

bool SettingsWindow::CreateTextFormats() {
    if (!m_ctx) {
        return false;
    }
    IDWriteFactory* dw = m_ctx->Graphics().DWriteFactory();
    if (!dw) {
        return false;
    }
    auto makeFmt = [&](float size, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT align,
                       Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) -> bool {
        if (FAILED(dw->CreateTextFormat(L"Segoe UI Variable", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                        DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &out))) {
            if (FAILED(dw->CreateTextFormat(L"Microsoft YaHei UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                            DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &out))) {
                return false;
            }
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
    const bool ok = makeFmt(16.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, m_headerFmt) &&
                    makeFmt(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, m_secFmt) &&
                    makeFmt(12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, m_labelFmt) &&
                    makeFmt(12.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, m_centerFmt);
    if (ok) {
        if (FAILED(dw->CreateTextFormat(L"Segoe Fluent Icons", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                        14.5f, L"", &m_fluentFmt))) {
            dw->CreateTextFormat(L"Segoe MDL2 Assets", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                 DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                 14.5f, L"", &m_fluentFmt);
        }
        if (m_fluentFmt) {
            m_fluentFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_fluentFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    return ok;
}

void SettingsWindow::ApplyBackdropAcrylic(bool /*isLightTheme*/) {
    GlassBackdrop::ApplyAcrylic(m_backdropHwnd, 0x0A000000u);
}

void SettingsWindow::SyncBounds() {
    if (!m_overlayHwnd) {
        return;
    }
    SetWindowPos(m_overlayHwnd, HWND_TOP, m_posX, m_posY, m_widthPx, m_heightPx, SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

void SettingsWindow::OnThemeChanged(bool isLightTheme) {
    m_isLightTheme = isLightTheme;
    if (m_isOpen) {
        ApplyBackdropAcrylic(isLightTheme);
        RenderNow();
    }
}

void SettingsWindow::OnDeviceLost() {
    if (m_isOpen) {
        ReleaseRenderResources();
    }
}

void SettingsWindow::OnDeviceRestored() {
    if (m_isOpen && CreateRenderResources()) {
        RenderNow();
    }
}

void SettingsWindow::RenderNow() {
    if (!m_isOpen || !m_d2dContext || !m_swapChain || !m_ctx) {
        return;
    }
    using Microsoft::WRL::ComPtr;
    const auto& cfg = m_ctx->ConfigMgr().Config();
    const TabLayout layout = BuildTabLayout(m_activeTab, *m_ctx, cfg, m_refs);
    const float viewH = kWinH - kHeaderH - kFooterH - 12.0f;
    m_maxScrollY = std::max(0.0f, layout.contentHeight - viewH);
    m_scrollY = std::clamp(m_scrollY, 0.0f, m_maxScrollY);

    m_d2dContext->BeginDraw();
    m_d2dContext->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
    m_d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    const D2D1_RECT_F full = D2D1::RectF(0.0f, 0.0f, kWinW, kWinH);
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(full, kCornerRadius, kCornerRadius);

    // 1. 三层暗色毛玻璃景深：L0 主底板 rgba(22,24,30,0.80) + 外圈深色压边 rgba(0,0,0,0.45) + 内圈顶部微高光 rgba(255,255,255,0.14)
    GlassBackdrop::DrawLiquidGlassSurface(
        m_d2dContext.Get(),
        m_ctx->Graphics().D2DFactory(),
        m_ctx->Graphics().BlurredWallpaper(),
        m_ctx->Graphics().WallpaperMonitorRect(),
        full,
        kCornerRadius,
        static_cast<float>(m_posX),
        static_cast<float>(m_posY),
        m_dpiScale,
        1.0f,
        false,
        false);

    ComPtr<ID2D1SolidColorBrush> veilBrush, sideTintBrush, dividerBrush, rowDivBrush, outerRimBrush;
    ComPtr<ID2D1SolidColorBrush> fgBrush, subBrush, mutedBrush, cardBrush, cardBorderBrush, hoverBrush;
    ComPtr<ID2D1SolidColorBrush> accentBrush, accentSoftBrush, accentBorderBrush, trackBrush, segBgBrush, segActiveBrush, whiteBrush, shadowBrush, okBrush;
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(22.0f / 255.0f, 24.0f / 255.0f, 30.0f / 255.0f, 0.80f), &veilBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.22f), &sideTintBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.07f), &dividerBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f), &rowDivBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.45f), &outerRimBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0xF5F7FA, 0.98f), &fgBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.68f), &subBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.45f), &mutedBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.055f), &cardBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.075f), &cardBorderBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.11f), &hoverBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0x0A84FF, 0.98f), &accentBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0x0A84FF, 0.22f), &accentSoftBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0x0A84FF, 0.50f), &accentBorderBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f), &trackBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.28f), &segBgBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f), &segActiveBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &whiteBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.34f), &shadowBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0x34D399, 0.98f), &okBrush);

    m_d2dContext->FillRoundedRectangle(rr, veilBrush.Get());

    // 圆角裁切内绘制左侧 190px 导航栏底色
    ComPtr<ID2D1RoundedRectangleGeometry> winClip;
    if (ID2D1Factory1* fac = m_ctx->Graphics().D2DFactory();
        fac && SUCCEEDED(fac->CreateRoundedRectangleGeometry(rr, &winClip))) {
        m_d2dContext->PushLayer(D2D1::LayerParameters1(full, winClip.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE), nullptr);
        m_d2dContext->FillRectangle(D2D1::RectF(0.0f, 0.0f, kSidebarW, kWinH), sideTintBrush.Get());
        m_d2dContext->PopLayer();
    }

    m_d2dContext->DrawLine(D2D1::Point2F(kSidebarW, 0.0f), D2D1::Point2F(kSidebarW, kWinH), dividerBrush.Get(), 1.0f);
    // 外圈深色压边 rgba(0,0,0,0.45) + 内圈顶部极细玻璃高光 rgba(255,255,255,0.14)
    m_d2dContext->DrawRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, kWinW - 0.5f, kWinH - 0.5f), kCornerRadius - 0.5f, kCornerRadius - 0.5f),
        outerRimBrush.Get(), 1.0f);
    D2D1_GRADIENT_STOP innerRimStops[3]{
        { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f) },
        { 0.30f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.05f) },
        { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.02f) }
    };
    ComPtr<ID2D1GradientStopCollection> innerRimCol;
    if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(innerRimStops, 3, &innerRimCol))) {
        ComPtr<ID2D1LinearGradientBrush> innerRimBr;
        if (SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(0.0f, kWinH)),
                innerRimCol.Get(), &innerRimBr))) {
            m_d2dContext->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(1.5f, 1.5f, kWinW - 1.5f, kWinH - 1.5f), kCornerRadius - 1.5f, kCornerRadius - 1.5f),
                innerRimBr.Get(), 1.0f);
        }
    }

    // 2. 左侧 190px 导航栏（图标 + 柔和胶囊选中态）
    m_d2dContext->DrawTextW(L"Vellum 琉光", 9, m_headerFmt.Get(), D2D1::RectF(20.0f, 16.0f, kSidebarW - 10.0f, 40.0f), fgBrush.Get());
    m_d2dContext->DrawTextW(L"系统设置", 4, m_labelFmt.Get(), D2D1::RectF(20.0f, 40.0f, kSidebarW - 10.0f, 60.0f), mutedBrush.Get());

    for (int i = 0; i < kTabCount; ++i) {
        const D2D1_RECT_F tr = GetTabRect(i);
        const bool active = (i == m_activeTab);
        const bool hov = PtInRectF(tr, m_mouseDipX, m_mouseDipY);
        if (active) {
            m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(tr, 10.0f, 10.0f), accentSoftBrush.Get());
        } else if (hov) {
            m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(tr, 10.0f, 10.0f), hoverBrush.Get());
        }
        if (m_fluentFmt) {
            m_d2dContext->DrawTextW(kTabIcons[i], 1, m_fluentFmt.Get(),
                                    D2D1::RectF(tr.left + 8.0f, tr.top, tr.left + 32.0f, tr.bottom),
                                    active ? accentBrush.Get() : subBrush.Get());
        }
        m_d2dContext->DrawTextW(kTabNames[i], static_cast<UINT32>(wcslen(kTabNames[i])), m_secFmt.Get(),
                                D2D1::RectF(tr.left + 36.0f, tr.top, tr.right - 8.0f, tr.bottom),
                                active ? fgBrush.Get() : subBrush.Get());
    }

    // 3. 右侧顶部标题栏与关闭按钮
    const wchar_t* curTitle = kTabNames[std::clamp(m_activeTab, 0, kTabCount - 1)];
    m_d2dContext->DrawTextW(curTitle, static_cast<UINT32>(wcslen(curTitle)), m_headerFmt.Get(),
                            D2D1::RectF(kSidebarW + 20.0f, 12.0f, kCloseBtn.left - 12.0f, 44.0f), fgBrush.Get());
    m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(kCloseBtn, 10.0f, 10.0f),
                                       PtInRectF(kCloseBtn, m_mouseDipX, m_mouseDipY) ? hoverBrush.Get() : cardBrush.Get());
    m_d2dContext->DrawTextW(L"×", 1, m_centerFmt.Get(), kCloseBtn, fgBrush.Get());
    m_d2dContext->DrawLine(D2D1::Point2F(kSidebarW + 16.0f, kHeaderH), D2D1::Point2F(kWinW - 16.0f, kHeaderH), dividerBrush.Get(), 0.5f);

    // 4. 右侧可滚动分组卡片内容区
    const D2D1_RECT_F clipRect = D2D1::RectF(kSidebarW + 2.0f, kHeaderH + 2.0f, kWinW - 2.0f, kWinH - kFooterH);
    m_d2dContext->PushAxisAlignedClip(clipRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    m_d2dContext->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, -m_scrollY));

    const float adjMouseY = m_mouseDipY + m_scrollY;
    const bool mouseInContent = PtInRectF(clipRect, m_mouseDipX, m_mouseDipY);

    for (const auto& cr : layout.cards) {
        m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(cr, 14.0f, 14.0f), cardBrush.Get());
        m_d2dContext->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(cr.left + 0.5f, cr.top + 0.5f, cr.right - 0.5f, cr.bottom - 0.5f), 13.5f, 13.5f),
            cardBorderBrush.Get(), 0.75f);
    }
    // 行间 0.5px rgba(255,255,255,0.06) 发丝分割线
    for (float dy : layout.rowDividers) {
        m_d2dContext->DrawLine(D2D1::Point2F(224.0f, dy), D2D1::Point2F(686.0f, dy), rowDivBrush.Get(), 0.5f);
    }
    for (const auto& sc : layout.segContainers) {
        m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(sc, 9.0f, 9.0f), segBgBrush.Get());
    }

    for (const auto& c : layout.ctrls) {
        const bool hov = mouseInContent && PtInRectF(c.rect, m_mouseDipX, adjMouseY);
        if (c.kind == CtrlKind::CardHeader) {
            m_d2dContext->DrawTextW(c.label.c_str(), static_cast<UINT32>(c.label.size()), m_secFmt.Get(), c.rect, subBrush.Get());
        } else if (c.kind == CtrlKind::Toggle) {
            if (hov) {
                m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(c.rect, 10.0f, 10.0f), hoverBrush.Get());
            }
            if (c.subLabel.empty()) {
                m_d2dContext->DrawTextW(c.label.c_str(), static_cast<UINT32>(c.label.size()), m_labelFmt.Get(),
                                        D2D1::RectF(c.rect.left + 8.0f, c.rect.top, c.rect.right - 58.0f, c.rect.bottom), fgBrush.Get());
            } else {
                m_d2dContext->DrawTextW(c.label.c_str(), static_cast<UINT32>(c.label.size()), m_secFmt.Get(),
                                        D2D1::RectF(c.rect.left + 8.0f, c.rect.top + 5.0f, c.rect.right - 58.0f, c.rect.top + 25.0f), fgBrush.Get());
                m_d2dContext->DrawTextW(c.subLabel.c_str(), static_cast<UINT32>(c.subLabel.size()), m_labelFmt.Get(),
                                        D2D1::RectF(c.rect.left + 8.0f, c.rect.top + 24.0f, c.rect.right - 58.0f, c.rect.bottom - 3.0f), mutedBrush.Get());
            }
            // 标准 38x22px 苹果风格胶囊开关 + 纯白 18px 圆钮带微投影
            const float cy = (c.rect.top + c.rect.bottom) * 0.5f;
            const D2D1_RECT_F pill = D2D1::RectF(c.rect.right - 46.0f, cy - 11.0f, c.rect.right - 8.0f, cy + 11.0f);
            m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(pill, 11.0f, 11.0f), c.checked ? accentBrush.Get() : trackBrush.Get());
            const float knobX = c.checked ? (pill.right - 11.0f) : (pill.left + 11.0f);
            m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, cy + 1.0f), 9.2f, 9.2f), shadowBrush.Get());
            m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, cy), 9.0f, 9.0f), whiteBrush.Get());
        } else if (c.kind == CtrlKind::Slider) {
            m_d2dContext->DrawTextW(c.label.c_str(), static_cast<UINT32>(c.label.size()), m_labelFmt.Get(),
                                    D2D1::RectF(c.rect.left + 8.0f, c.rect.top, c.sliderRect.left - 10.0f, c.rect.bottom), fgBrush.Get());
            const float cy = (c.sliderRect.top + c.sliderRect.bottom) * 0.5f;
            const bool slHov = (m_draggingSlider == c.id) || (mouseInContent && PtInRectF(c.sliderRect, m_mouseDipX, adjMouseY));
            m_d2dContext->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(c.sliderRect.left, cy - 3.0f, c.sliderRect.right, cy + 3.0f), 3.0f, 3.0f),
                trackBrush.Get());
            const float fx = c.sliderRect.left + c.ratio * (c.sliderRect.right - c.sliderRect.left);
            m_d2dContext->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(c.sliderRect.left, cy - 3.0f, std::max(fx, c.sliderRect.left + 6.0f), cy + 3.0f), 3.0f, 3.0f),
                accentBrush.Get());
            const float thumbR = slHov ? 8.6f : 7.5f;
            m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(fx, cy + 1.2f), thumbR + 0.5f, thumbR + 0.5f), shadowBrush.Get());
            m_d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(fx, cy), thumbR, thumbR), whiteBrush.Get());
            m_labelFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            m_d2dContext->DrawTextW(c.valueText.c_str(), static_cast<UINT32>(c.valueText.size()), m_labelFmt.Get(),
                                    D2D1::RectF(c.sliderRect.right + 8.0f, c.rect.top, c.rect.right - 8.0f, c.rect.bottom), subBrush.Get());
            m_labelFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        } else if (c.kind == CtrlKind::Button) {
            ID2D1Brush* bg = c.accent
                ? (hov ? accentBrush.Get() : accentSoftBrush.Get())
                : (hov ? hoverBrush.Get() : cardBrush.Get());
            m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(c.rect, 9.0f, 9.0f), bg);
            m_d2dContext->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(c.rect.left + 0.5f, c.rect.top + 0.5f, c.rect.right - 0.5f, c.rect.bottom - 0.5f), 8.5f, 8.5f),
                c.accent ? accentBorderBrush.Get() : cardBorderBrush.Get(), 0.75f);
            m_d2dContext->DrawTextW(c.label.c_str(), static_cast<UINT32>(c.label.size()), m_centerFmt.Get(), c.rect, fgBrush.Get());
        } else if (c.kind == CtrlKind::SegmentedRow) {
            m_d2dContext->DrawTextW(c.label.c_str(), static_cast<UINT32>(c.label.size()), m_labelFmt.Get(),
                                    D2D1::RectF(c.rect.left + 8.0f, c.rect.top, c.rect.right, c.rect.bottom), fgBrush.Get());
        }
    }

    // Segmented Control 选中胶囊块
    for (const auto& b : layout.segs) {
        const bool hov = mouseInContent && PtInRectF(b.rect, m_mouseDipX, adjMouseY);
        if (b.active) {
            m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(b.rect, 7.0f, 7.0f), segActiveBrush.Get());
            m_d2dContext->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(b.rect.left + 0.5f, b.rect.top + 0.5f, b.rect.right - 0.5f, b.rect.bottom - 0.5f), 6.5f, 6.5f),
                cardBorderBrush.Get(), 0.75f);
        } else if (hov) {
            m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(b.rect, 7.0f, 7.0f), hoverBrush.Get());
        }
        m_d2dContext->DrawTextW(b.label.c_str(), static_cast<UINT32>(b.label.size()), m_centerFmt.Get(), b.rect,
                                b.active ? whiteBrush.Get() : subBrush.Get());
    }

    m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
    m_d2dContext->PopAxisAlignedClip();

    // 5. 底部状态提示 / 快捷键说明
    if (!m_statusMsg.empty()) {
        m_d2dContext->DrawTextW(m_statusMsg.c_str(), static_cast<UINT32>(m_statusMsg.size()), m_labelFmt.Get(),
                                D2D1::RectF(kSidebarW + 20.0f, kWinH - kFooterH + 4.0f, kWinW - 20.0f, kWinH - 6.0f), okBrush.Get());
    } else {
        m_d2dContext->DrawTextW(L"启动台热键：Alt + Space   ·   滚轮可滚动查看更多选项", 28, m_labelFmt.Get(),
                                D2D1::RectF(kSidebarW + 20.0f, kWinH - kFooterH + 4.0f, kWinW - 20.0f, kWinH - 6.0f), mutedBrush.Get());
    }

    HRESULT hr = m_d2dContext->EndDraw();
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

void SettingsWindow::HandleSliderDrag(float dipX) {
    if (!m_ctx || m_draggingSlider <= 0) {
        return;
    }
    const float span = std::max(1.0f, m_draggingSliderRect.right - m_draggingSliderRect.left);
    const float t = std::clamp((dipX - m_draggingSliderRect.left) / span, 0.0f, 1.0f);
    auto& cfg = m_ctx->ConfigMgr().Config();
    if (m_draggingSlider == 1) {
        cfg.dockOpacity = 0.35f + t * 0.65f;
    } else if (m_draggingSlider == 2) {
        cfg.dockCornerRadius = std::round(8.0f + t * 20.0f);
    } else if (m_draggingSlider == 3) {
        cfg.iconSize = std::round(36.0f + t * 28.0f);
    } else if (m_draggingSlider == 4) {
        cfg.maxScale = 1.15f + t * 0.60f;
    } else if (m_draggingSlider == 5) {
        cfg.dockIconSpacing = std::round(4.0f + t * 20.0f);
    } else if (m_draggingSlider == 6) {
        cfg.dockReach = 1.6f + t * 2.4f;
    } else if (m_draggingSlider == 7) {
        cfg.dockPositionOffset = std::round(t * 50.0f);
    } else if (m_draggingSlider == 8) {
        cfg.dockReflectionRatio = std::round(t * 100.0f);
        cfg.dockReflection = cfg.dockReflectionRatio > 0.5f;
    }
    if (m_refs.dock) {
        m_refs.dock->ApplyAppearanceConfig();
    }
    RenderNow();
}

void SettingsWindow::BrowseWallpaperFile() {
    wchar_t fileBuf[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = m_overlayHwnd;
    ofn.lpstrFilter = L"壁纸图片与视频\0*.jpg;*.jpeg;*.png;*.bmp;*.webp;*.mp4;*.webm;*.mkv;*.mov\0所有文件\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn) && m_refs.wallpaper) {
        m_refs.wallpaper->SetWallpaperPath(fileBuf);
        m_statusMsg = L"已应用新壁纸";
        RenderNow();
    }
}

void SettingsWindow::ExportConfigPreset() {
    if (!m_ctx) {
        return;
    }
    wchar_t fileBuf[MAX_PATH] = L"Vellum-preset.json";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = m_overlayHwnd;
    ofn.lpstrFilter = L"JSON 配置文件\0*.json\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrDefExt = L"json";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR;
    if (GetSaveFileNameW(&ofn)) {
        m_statusMsg = m_ctx->ConfigMgr().ExportToFile(fileBuf) ? L"配置预设已导出" : L"导出失败";
        RenderNow();
    }
}

void SettingsWindow::ImportConfigPreset() {
    if (!m_ctx) {
        return;
    }
    wchar_t fileBuf[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = m_overlayHwnd;
    ofn.lpstrFilter = L"JSON 配置文件\0*.json\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn) && m_ctx->ConfigMgr().ImportFromFile(fileBuf)) {
        const auto& cfg = m_ctx->ConfigMgr().Config();
        if (m_refs.dock) {
            m_refs.dock->SetEnabled(cfg.dockEnabled);
            m_refs.dock->ApplyAppearanceConfig();
        }
        if (m_refs.widgets) {
            m_refs.widgets->SetWidgetEnabled(WidgetManager::WidgetId::Clock, cfg.clockWidget.enabled);
            m_refs.widgets->SetWidgetEnabled(WidgetManager::WidgetId::Music, cfg.musicWidget.enabled);
            m_refs.widgets->SetWidgetEnabled(WidgetManager::WidgetId::Lyric, cfg.lyricWidget.enabled);
        }
        if (m_refs.wallpaper) {
            m_refs.wallpaper->SetEnabled(cfg.wallpaper.enabled);
        }
        if (m_refs.statusBar) {
            m_refs.statusBar->SetEnabled(cfg.statusBarEnabled);
        }
        DesktopHelper::SetWorkAreaReserveDip(cfg.reserveBarWorkArea ? 68 : 0);
        DesktopHelper::SetHideSecondaryTaskbars(cfg.hideSecondaryTaskbars);
        WindowPreviewPopup::SetNcmCdpSyncEnabled(cfg.enableNcmCdpSync);
        m_ctx->Media().SetOnlineLyricsEnabled(cfg.onlineLyricsEnabled);
        m_ctx->Media().SetNcmCdpSyncEnabled(cfg.enableNcmCdpSync);
        m_ctx->RebindHotKeys();
        m_statusMsg = L"配置预设已导入并生效";
        RenderNow();
    }
}

void SettingsWindow::HandleClick(float dipX, float dipY) {
    if (!m_ctx) {
        return;
    }
    if (PtInRectF(kCloseBtn, dipX, dipY)) {
        CloseNow();
        return;
    }
    for (int i = 0; i < kTabCount; ++i) {
        if (PtInRectF(GetTabRect(i), dipX, dipY)) {
            if (m_activeTab != i) {
                m_activeTab = i;
                m_scrollY = 0.0f;
                RenderNow();
            }
            return;
        }
    }

    const D2D1_RECT_F clipRect = D2D1::RectF(kSidebarW + 2.0f, kHeaderH + 2.0f, kWinW - 2.0f, kWinH - kFooterH);
    if (!PtInRectF(clipRect, dipX, dipY)) {
        return;
    }
    const float adjY = dipY + m_scrollY;
    const TabLayout layout = BuildTabLayout(m_activeTab, *m_ctx, m_ctx->ConfigMgr().Config(), m_refs);

    int hitId = kActNone;
    for (const auto& b : layout.segs) {
        if (PtInRectF(b.rect, dipX, adjY)) {
            hitId = b.id;
            break;
        }
    }
    if (hitId == kActNone) {
        for (const auto& c : layout.ctrls) {
            if ((c.kind == CtrlKind::Toggle || c.kind == CtrlKind::Button) && PtInRectF(c.rect, dipX, adjY)) {
                hitId = c.id;
                break;
            }
        }
    }
    if (hitId == kActNone) {
        return;
    }

    auto& cfg = m_ctx->ConfigMgr().Config();
    switch (hitId) {
    case kActBtnEdgeBottom: cfg.dockEdge = 0; if (m_refs.dock) m_refs.dock->ApplyAppearanceConfig(); m_ctx->ConfigMgr().Save(); RenderNow(); return;
    case kActBtnEdgeTop:    cfg.dockEdge = 1; if (m_refs.dock) m_refs.dock->ApplyAppearanceConfig(); m_ctx->ConfigMgr().Save(); RenderNow(); return;
    case kActBtnEdgeLeft:   cfg.dockEdge = 2; if (m_refs.dock) m_refs.dock->ApplyAppearanceConfig(); m_ctx->ConfigMgr().Save(); RenderNow(); return;
    case kActBtnEdgeRight:  cfg.dockEdge = 3; if (m_refs.dock) m_refs.dock->ApplyAppearanceConfig(); m_ctx->ConfigMgr().Save(); RenderNow(); return;
    case kActBtnPosCenter:  cfg.dockPositionMode = 0; if (m_refs.dock) m_refs.dock->ApplyAppearanceConfig(); m_ctx->ConfigMgr().Save(); RenderNow(); return;
    case kActBtnPosStart:   cfg.dockPositionMode = 1; if (m_refs.dock) m_refs.dock->ApplyAppearanceConfig(); m_ctx->ConfigMgr().Save(); RenderNow(); return;
    case kActBtnPosEnd:     cfg.dockPositionMode = 2; if (m_refs.dock) m_refs.dock->ApplyAppearanceConfig(); m_ctx->ConfigMgr().Save(); RenderNow(); return;
    case kActBtnSaveDockLayout:
        cfg.dockInitialized = true;
        m_statusMsg = m_ctx->ConfigMgr().Save() ? L"Dock 布局已原子写入 config.json" : L"保存 Dock 布局失败";
        RenderNow();
        return;
    case kActSwDock:
        if (m_refs.dock) { m_refs.dock->SetEnabled(!m_refs.dock->IsEnabled()); RenderNow(); }
        return;
    case kActSwClock:
        if (m_refs.widgets) {
            bool cur = m_refs.widgets->IsWidgetEnabled(WidgetManager::WidgetId::Clock);
            m_refs.widgets->SetWidgetEnabled(WidgetManager::WidgetId::Clock, !cur);
            RenderNow();
        }
        return;
    case kActSwMusic:
        if (m_refs.widgets) {
            bool cur = m_refs.widgets->IsWidgetEnabled(WidgetManager::WidgetId::Music);
            m_refs.widgets->SetWidgetEnabled(WidgetManager::WidgetId::Music, !cur);
            RenderNow();
        }
        return;
    case kActSwWall:
        if (m_refs.wallpaper) {
            if (!m_refs.wallpaper->IsEnabled() && cfg.wallpaper.path.empty()) {
                BrowseWallpaperFile();
            } else {
                m_refs.wallpaper->SetEnabled(!m_refs.wallpaper->IsEnabled());
                RenderNow();
            }
        }
        return;
    case kActBtnPickWall:    BrowseWallpaperFile(); return;
    case kActBtnFitFill:     if (m_refs.wallpaper) { m_refs.wallpaper->SetFitMode(0); RenderNow(); } return;
    case kActBtnFitContain:  if (m_refs.wallpaper) { m_refs.wallpaper->SetFitMode(1); RenderNow(); } return;
    case kActBtnFitCenter:   if (m_refs.wallpaper) { m_refs.wallpaper->SetFitMode(2); RenderNow(); } return;
    case kActBtnRestoreWall:
        if (m_refs.wallpaper) {
            m_refs.wallpaper->RestoreSystemWallpaper();
            m_statusMsg = L"已还原系统原壁纸并释放壁纸引擎资源";
            RenderNow();
        }
        return;
    case kActSwHideTaskbar: {
        bool next = !cfg.hideSystemTaskbar;
        m_ctx->SetSystemTaskbarHidden(next);
        m_statusMsg = next ? L"已隐藏原版 Windows 任务栏（退出或关闭将自动恢复）" : L"已恢复原版 Windows 任务栏";
        RenderNow();
        return;
    }
    case kActBtnRestoreTaskbar:
        m_ctx->ForceRestoreSystemTaskbar();
        m_statusMsg = L"已强制恢复原版 Windows 任务栏";
        RenderNow();
        return;
    case kActSwAutoStart: {
        bool next = !DesktopHelper::IsAutoStartEnabled();
        if (DesktopHelper::SetAutoStartEnabled(next)) {
            cfg.autoStart = next;
            m_ctx->ConfigMgr().Save();
        }
        RenderNow();
        return;
    }
    case kActSwLyrics: {
        bool next = !cfg.onlineLyricsEnabled;
        cfg.onlineLyricsEnabled = next;
        m_ctx->Media().SetOnlineLyricsEnabled(next);
        m_ctx->ConfigMgr().Save();
        RenderNow();
        return;
    }
    case kActThemeFrost:    m_ctx->SetThemePreset("frost"); m_statusMsg = L"已切换至 霜雪 Frost 主题"; RenderNow(); return;
    case kActThemeDeepTeal: m_ctx->SetThemePreset("deep_teal"); m_statusMsg = L"已切换至 深青 Deep Teal 主题"; RenderNow(); return;
    case kActThemeObsidian: m_ctx->SetThemePreset("obsidian"); m_statusMsg = L"已切换至 曜黑 Obsidian 主题"; RenderNow(); return;
    case kActThemeSand:     m_ctx->SetThemePreset("sand"); m_statusMsg = L"已切换至 暖沙 Warm Sand 主题"; RenderNow(); return;
    case kActThemeClear:    m_ctx->SetThemePreset("clear"); m_statusMsg = L"已切换至 澄透 Clear Glass 主题"; RenderNow(); return;
    case kActSwStatusBar:
        if (m_refs.statusBar) { m_refs.statusBar->SetEnabled(!m_refs.statusBar->IsEnabled()); RenderNow(); }
        return;
    case kActSwUnifiedBar:
        m_ctx->SetUnifiedBarMode(!cfg.unifiedBarMode);
        m_statusMsg = cfg.unifiedBarMode ? L"已开启单条融合胶囊底栏" : L"已切换至三岛分离底栏";
        RenderNow();
        return;
    case kActSwBulge:
        m_ctx->SetBulgeEffect(!cfg.bulgeEffect);
        RenderNow();
        return;
    case kActSwExcludeCapture:
        m_ctx->SetExcludeFromCapture(!cfg.excludeFromCapture);
        RenderNow();
        return;
    case kActSwWinKeyLucent:
        m_ctx->SetWinKeyLucentFirst(!cfg.winKeyLucentFirst);
        RenderNow();
        return;
    case kActSwReserveWorkArea:
        m_ctx->SetReserveBarWorkArea(!cfg.reserveBarWorkArea);
        m_statusMsg = cfg.reserveBarWorkArea ? L"已保留底栏工作区安全边距（不遮挡最大化窗口）" : L"已关闭安全边距（工作区铺满全屏）";
        RenderNow();
        return;
    case kActSwHideSecondaryTaskbars:
        m_ctx->SetHideSecondaryTaskbars(!cfg.hideSecondaryTaskbars);
        m_statusMsg = cfg.hideSecondaryTaskbars ? L"副屏原生任务栏已隐藏" : L"副屏原生任务栏已保留";
        RenderNow();
        return;
    case kActSwLyric:
        if (m_refs.widgets) {
            bool cur = m_refs.widgets->IsWidgetEnabled(WidgetManager::WidgetId::Lyric);
            m_refs.widgets->SetWidgetEnabled(WidgetManager::WidgetId::Lyric, !cur);
            RenderNow();
        }
        return;
    case kActSwNcmCdpSync: {
        bool next = !cfg.enableNcmCdpSync;
        m_ctx->SetNcmCdpSyncEnabled(next);
        m_statusMsg = next ? L"已开启网易云 9222 进度同步（重启网易云生效）" : L"已关闭网易云 9222 调试口注入与后台同步";
        RenderNow();
        return;
    }
    case kActHkLauncherAltSpace:      m_ctx->SetHotkeyPreset(0, "alt+space"); RenderNow(); return;
    case kActHkLauncherCtrlSpace:     m_ctx->SetHotkeyPreset(0, "ctrl+space"); RenderNow(); return;
    case kActHkLauncherWinShiftSpace: m_ctx->SetHotkeyPreset(0, "win+shift+space"); RenderNow(); return;
    case kActHkLauncherOff:           m_ctx->SetHotkeyPreset(0, "off"); RenderNow(); return;
    case kActHkDockWinInsert:         m_ctx->SetHotkeyPreset(1, "win+insert"); RenderNow(); return;
    case kActHkDockAltD:              m_ctx->SetHotkeyPreset(1, "alt+d"); RenderNow(); return;
    case kActHkDockOff:               m_ctx->SetHotkeyPreset(1, "off"); RenderNow(); return;
    case kActHkTunerCtrlShiftG:       m_ctx->SetHotkeyPreset(2, "ctrl+shift+g"); RenderNow(); return;
    case kActHkTunerOff:              m_ctx->SetHotkeyPreset(2, "off"); RenderNow(); return;
    case kActBtnOpenDataDir: {
        const auto dir = AppPaths::GetDataDir().wstring();
        ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        m_statusMsg = L"已打开数据目录";
        RenderNow();
        return;
    }
    case kActBtnExport: ExportConfigPreset(); return;
    case kActBtnImport: ImportConfigPreset(); return;
    default:
        break;
    }
}

LRESULT CALLBACK SettingsWindow::BackdropWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    return GlassBackdrop::HandleBackdropMessage(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK SettingsWindow::OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    SettingsWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<SettingsWindow*>(cs->lpCreateParams);
        if (self) {
            self->m_overlayHwnd = hwnd;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<SettingsWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        return self->HandleMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT SettingsWindow::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_DPICHANGED: {
        const UINT newDpi = HIWORD(wParam);
        if (newDpi >= 72) {
            m_dpiScale = static_cast<float>(newDpi) / 96.0f;
            m_widthPx = static_cast<int>(std::lround(kWinW * m_dpiScale));
            m_heightPx = static_cast<int>(std::lround(kWinH * m_dpiScale));
            if (const auto* suggested = reinterpret_cast<const RECT*>(lParam)) {
                m_posX = suggested->left;
                m_posY = suggested->top;
            }
            ReleaseRenderResources();
            if (CreateRenderResources()) {
                SyncBounds();
                RenderNow();
            }
        }
        return 0;
    }

    case WM_LBUTTONDOWN: {
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        const D2D1_RECT_F clipRect = D2D1::RectF(kSidebarW + 2.0f, kHeaderH + 2.0f, kWinW - 2.0f, kWinH - kFooterH);
        if (m_ctx && PtInRectF(clipRect, dipX, dipY)) {
            const float adjY = dipY + m_scrollY;
            const TabLayout layout = BuildTabLayout(m_activeTab, *m_ctx, m_ctx->ConfigMgr().Config(), m_refs);
            for (const auto& c : layout.ctrls) {
                if (c.kind == CtrlKind::Slider && PtInRectF(c.sliderRect, dipX, adjY)) {
                    m_draggingSlider = c.id;
                    m_draggingSliderRect = c.sliderRect;
                    SetCapture(m_overlayHwnd);
                    HandleSliderDrag(dipX);
                    return 0;
                }
            }
        }
        if (PtInRectF(kTitleBar, dipX, dipY)) {
            POINT pt{};
            GetCursorPos(&pt);
            m_draggingWindow = true;
            m_dragOffset.x = pt.x - m_posX;
            m_dragOffset.y = pt.y - m_posY;
            SetCapture(m_overlayHwnd);
            return 0;
        }
        return 0;
    }

    case WM_MOUSEWHEEL: {
        const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        m_scrollY = std::clamp(m_scrollY - (static_cast<float>(delta) / 120.0f) * 42.0f, 0.0f, m_maxScrollY);
        RenderNow();
        return 0;
    }

    case WM_CAPTURECHANGED:
    case WM_CANCELMODE:
        m_draggingWindow = false;
        m_draggingSlider = 0;
        return 0;

    case WM_MOUSEMOVE: {
        if (m_draggingWindow) {
            POINT pt{};
            GetCursorPos(&pt);
            m_posX = pt.x - m_dragOffset.x;
            m_posY = pt.y - m_dragOffset.y;
            SyncBounds();
            return 0;
        }
        m_mouseDipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        m_mouseDipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        if (m_draggingSlider != 0) {
            HandleSliderDrag(m_mouseDipX);
        } else {
            RenderNow();
        }
        return 0;
    }

    case WM_LBUTTONUP: {
        if (m_draggingWindow) {
            m_draggingWindow = false;
            ReleaseCapture();
            return 0;
        }
        if (m_draggingSlider != 0) {
            m_draggingSlider = 0;
            ReleaseCapture();
            if (m_ctx) {
                m_ctx->ConfigMgr().Save();
            }
            return 0;
        }
        float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        HandleClick(dipX, dipY);
        return 0;
    }

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            CloseNow();
            return 0;
        }
        break;

    case WM_CLOSE:
        CloseNow();
        return 0;

    default:
        break;
    }
    return DefWindowProcW(m_overlayHwnd, msg, wParam, lParam);
}

} // namespace lg
