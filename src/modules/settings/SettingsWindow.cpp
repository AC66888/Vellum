#include "modules/settings/SettingsWindow.h"
#include "core/AppContext.h"
#include "core/AppPaths.h"
#include "core/DesktopHelper.h"
#include "core/GlassBackdrop.h"
#include "core/WindowPreviewPopup.h"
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

bool PtInRectF(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

constexpr D2D1_RECT_F kCloseBtn = { 676.0f, 14.0f, 704.0f, 42.0f };
constexpr D2D1_RECT_F kTitleBar = { 0.0f, 0.0f, 670.0f, 52.0f };

enum class CtrlKind { CardHeader, Toggle, Slider, Button, SegmentedRow, HotkeyRow };

struct SettingCtrl {
    CtrlKind kind = CtrlKind::Toggle;
    int id = 0;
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

enum ActionId : int {
    kActNone = 0,
    kActSwDock,
    kActSwDockAutoHide,
    kActSwDockReflection,
    kActSwDockShowLaunchpad,
    kActSwDockShowSettings,
    kActSwDockShowCC,
    kActSwDockShowTrash,
    kActSwStatusBar,
    kActSwUnifiedBar,
    kActSwStatusMetrics,
    kActSwBulge,
    kActSwExcludeCapture,
    kActSwWinKeyLucent,
    kActSwReserveWorkArea,
    kActSwHideSecondaryTaskbars,
    kActBtnBarHideOff,
    kActBtnBarHideEdge,
    kActBtnBarHideSmart,
    kActSwClock,
    kActSwMusic,
    kActSwLyric,
    kActSwSysMonitor,
    kActSwNote,
    kActSwWall,
    kActSwWallPauseBat,
    kActSwHideTaskbar,
    kActSwAutoStart,
    kActSwLyrics,
    kActSwLyricsBrowsers,
    kActSwLyricsTranslation,
    kActSwNcmCdpSync,
    kActBtnLyricModePv,
    kActBtnLyricModeBar,
    kActBtnClearLyricCache,
    kActBtnResetWidgets,
    kActThemeFrost,
    kActThemeDeepTeal,
    kActThemeObsidian,
    kActThemeSand,
    kActThemeClear,
    kActBtnEdgeBottom,
    kActBtnEdgeTop,
    kActBtnEdgeLeft,
    kActBtnEdgeRight,
    kActBtnPosCenter,
    kActBtnPosStart,
    kActBtnPosEnd,
    kActBtnSaveDockLayout,
    kActBtnPickWall,
    kActBtnWallShaderFile,
    kActBtnWallShaderAurora,
    kActBtnWallShaderOcean,
    kActBtnFitFill,
    kActBtnFitContain,
    kActBtnFitCenter,
    kActBtnRestoreWall,
    kActBtnExport,
    kActBtnImport,
    kActBtnOpenDataDir,
    kActBtnRestoreTaskbar,
    kActHotkeySlotBase = 1000 // 1000..1007 对应 8 个热键槽位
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
    L"\uE790",
    L"\uE713",
    L"\uE737",
    L"\uE706",
    L"\uEB9F",
    L"\uE765"
};

std::wstring FormatHotkeyStatusBadge(int status) {
    if (status == 1) return L"已生效";
    if (status == 2) return L"冲突";
    return L"已禁用";
}

std::string VkToSpecToken(UINT vk) {
    if (vk >= 'A' && vk <= 'Z') {
        return std::string(1, static_cast<char>(vk - 'A' + 'a'));
    }
    if (vk >= '0' && vk <= '9') {
        return std::string(1, static_cast<char>(vk));
    }
    if (vk >= VK_F1 && vk <= VK_F12) {
        return "f" + std::to_string(vk - VK_F1 + 1);
    }
    switch (vk) {
    case VK_SPACE:      return "space";
    case VK_INSERT:     return "insert";
    case VK_HOME:       return "home";
    case VK_END:        return "end";
    case VK_PRIOR:      return "pageup";
    case VK_NEXT:       return "pagedown";
    case VK_TAB:        return "tab";
    case VK_OEM_3:      return "`";
    case VK_OEM_4:      return "[";
    case VK_OEM_6:      return "]";
    case VK_OEM_MINUS:  return "-";
    case VK_OEM_PLUS:   return "=";
    case VK_OEM_COMMA:  return ",";
    case VK_OEM_PERIOD: return ".";
    case VK_OEM_2:      return "/";
    case VK_OEM_1:      return ";";
    case VK_OEM_7:      return "'";
    case VK_UP:         return "up";
    case VK_DOWN:       return "down";
    case VK_LEFT:       return "left";
    case VK_RIGHT:      return "right";
    default:            return {};
    }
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
    const SettingsWindow::ModuleRefs& refs,
    int recordingSlot)
{
    TabLayout out;
    const float left = 210.0f;
    const float right = 696.0f;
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

    auto addHotkeyRow = [&](int slot, const wchar_t* label, const std::string& spec) {
        maybeDivider();
        SettingCtrl c;
        c.kind = CtrlKind::HotkeyRow;
        c.id = kActHotkeySlotBase + slot;
        c.rect = D2D1::RectF(left + 12.0f, y, right - 12.0f, y + 40.0f);
        c.sliderRect = D2D1::RectF(right - 220.0f, y + 5.0f, right - 14.0f, y + 35.0f);
        c.label = label;
        c.checked = (recordingSlot == slot);
        if (recordingSlot == slot) {
            c.valueText = L"按下组合键… (Esc 取消 / Del 禁用)";
            c.accent = true;
        } else {
            const int st = ctx.HotkeyStatus(slot);
            c.valueText = AppContext::FormatHotkeyLabel(spec) + L"  ·  " + FormatHotkeyStatusBadge(st);
            c.accent = (st == 2);
        }
        out.ctrls.push_back(std::move(c));
        y += 44.0f;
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
        addToggle(kActSwAutoStart, L"开机自启", L"登录 Windows 后静默启动 Vellum（自动校准可执行路径）", DesktopHelper::IsAutoStartEnabled());
        addToggle(kActSwWinKeyLucent, L"单按 Win 键优先呼出启动台", L"再按一次放行系统开始菜单；关闭则零全局键盘钩子", cfg.winKeyLucentFirst);
        endCard(cardY);
    } else if (tab == 1) {
        beginCard(L"底栏与任务栏接管", cardY);
        addToggle(kActSwStatusBar, L"启用液态玻璃底栏", L"关闭即销毁底栏窗口与 GPU 渲染资源", refs.statusBar ? refs.statusBar->IsEnabled() : cfg.statusBarEnabled);
        addToggle(kActSwHideTaskbar, L"隐藏原版 Windows 主屏任务栏", L"配备外部看门狗守卫，退出或异常强杀均自动恢复", cfg.hideSystemTaskbar);
        addSegRow(L"底栏自动隐藏", {
            { kActBtnBarHideOff,   L"始终显示", cfg.statusBarAutoHide == 0 },
            { kActBtnBarHideEdge,  L"触底唤出", cfg.statusBarAutoHide == 1 },
            { kActBtnBarHideSmart, L"智能避让", cfg.statusBarAutoHide == 2 }
        });
        addToggle(kActSwStatusMetrics, L"底栏显示实时 CPU / 内存性能胶囊", L"单条融合底栏空闲空间足够时自动呈现系统占用", cfg.statusBarShowMetrics);
        addToggle(kActSwReserveWorkArea, L"为最大化窗口保留底栏安全边距", L"防止最大化窗口底部状态栏与输入框被底栏遮挡", cfg.reserveBarWorkArea);
        addToggle(kActSwHideSecondaryTaskbars, L"同时隐藏副屏原生任务栏", L"默认关闭：多显示器副屏保留 Windows 原生任务栏", cfg.hideSecondaryTaskbars);
        addButton(kActBtnRestoreTaskbar, L"强制恢复系统任务栏与工作区（急救）", false);
        endCard(cardY);
    } else if (tab == 2) {
        beginCard(L"Dock 布局与位置", cardY);
        addToggle(kActSwDock, L"启用悬浮 Dock", L"支持拖拽重排、PWA 独立图标归类与窗口预览", refs.dock ? refs.dock->IsEnabled() : cfg.dockEnabled);
        addToggle(kActSwDockAutoHide, L"贴边自动隐藏 Dock", L"鼠标滑至停靠边缘唤出，离开自动收回", cfg.dockAutoHide != 0);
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

        beginCard(L"Dock 外观参数（松手自动落盘）", cardY);
        swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.dockOpacity * 100.0f)));
        addSlider(1, L"背景不透明度", (cfg.dockOpacity - 0.35f) / 0.65f, buf);
        swprintf_s(buf, L"%.0f px", cfg.iconSize);
        addSlider(3, L"图标大小", (cfg.iconSize - 32.0f) / 40.0f, buf);
        swprintf_s(buf, L"%.0f px", cfg.dockCornerRadius);
        addSlider(2, L"胶囊圆角", (cfg.dockCornerRadius - 8.0f) / 20.0f, buf);
        swprintf_s(buf, L"%.2fx", cfg.maxScale);
        addSlider(4, L"悬停放大倍率", (cfg.maxScale - 1.0f) / 1.0f, buf);
        swprintf_s(buf, L"%.0f px", cfg.dockIconSpacing);
        addSlider(5, L"图标间距", (cfg.dockIconSpacing - 4.0f) / 20.0f, buf);
        swprintf_s(buf, L"%.1fx", cfg.dockReach);
        addSlider(6, L"鱼眼波及范围", (cfg.dockReach - 1.6f) / 2.4f, buf);
        swprintf_s(buf, L"%d px", cfg.bottomMargin);
        addSlider(9, L"屏幕边缘边距", static_cast<float>(cfg.bottomMargin) / 48.0f, buf);
        swprintf_s(buf, L"%.0f%%", cfg.dockPositionOffset);
        addSlider(7, L"位置偏移", cfg.dockPositionOffset / 50.0f, buf);
        addToggle(kActSwDockReflection, L"图标底部玻璃倒影", nullptr, cfg.dockReflection);
        swprintf_s(buf, L"%.0f%%", cfg.dockReflectionRatio);
        addSlider(8, L"玻璃倒影强度", cfg.dockReflectionRatio / 100.0f, buf);
        endCard(cardY);

        beginCard(L"Dock 内置图标显示", cardY);
        addToggle(kActSwDockShowLaunchpad, L"显示「启动台」图标", nullptr, cfg.dockShowLaunchpad);
        addToggle(kActSwDockShowSettings, L"显示「设置中心」图标", nullptr, cfg.dockShowSettings);
        addToggle(kActSwDockShowCC, L"显示「控制中心」图标", nullptr, cfg.dockShowControlCenter);
        addToggle(kActSwDockShowTrash, L"显示「回收站」图标", nullptr, cfg.dockShowRecycleBin);
        endCard(cardY);
    } else if (tab == 3) {
        beginCard(L"桌面小组件（关闭即销毁窗口与显存）", cardY);
        addToggle(kActSwClock, L"桌面时钟与天气小组件", L"贴壁纸层显示；右键可切换 12/24h、秒针与手动选择城市", refs.widgets ? refs.widgets->IsWidgetEnabled(WidgetManager::WidgetId::Clock) : cfg.clockWidget.enabled);
        addToggle(kActSwMusic, L"桌面音乐控制小组件", L"原生 SMTC 媒体控制、专辑封面与一键锁定媒体源", refs.widgets ? refs.widgets->IsWidgetEnabled(WidgetManager::WidgetId::Music) : cfg.musicWidget.enabled);
        addToggle(kActSwLyric, L"桌面歌词小组件", L"支持全屏电影级 PV 歌词与桌面底部 KTV 双语字幕双模式", refs.widgets ? refs.widgets->IsWidgetEnabled(WidgetManager::WidgetId::Lyric) : cfg.lyricWidget.enabled);
        addToggle(kActSwSysMonitor, L"系统性能监控小组件", L"原生 Win32 实时展示 CPU / 内存 / 实时网速与 GPU 显存占用", refs.widgets ? refs.widgets->IsWidgetEnabled(WidgetManager::WidgetId::SysMonitor) : cfg.sysMonitorWidget.enabled);
        addToggle(kActSwNote, L"桌面便签与番茄钟小组件", L"液态玻璃桌面便签，内置 25 分钟专注番茄钟与自动落盘", refs.widgets ? refs.widgets->IsWidgetEnabled(WidgetManager::WidgetId::Note) : cfg.noteWidget.enabled);
        addButton(kActBtnResetWidgets, L"重置全部小组件位置至当前主屏默认布局", false);
        endCard(cardY);

        beginCard(L"歌词引擎与媒体外联", cardY);
        addSegRow(L"歌词显示模式", {
            { kActBtnLyricModePv,  L"全屏电影 PV", cfg.lyricMode == 0 },
            { kActBtnLyricModeBar, L"底部 KTV 字幕", cfg.lyricMode == 1 }
        });
        addToggle(kActSwLyrics, L"在线歌词匹配（music.163.com / lrclib.net）", L"自动拉取 LRC 时间轴歌词并缓存至本地（最多保留 200 首）", cfg.onlineLyricsEnabled);
        addToggle(kActSwLyricsTranslation, L"显示双语翻译歌词", L"优先拉取网易云中文翻译轨并随主歌词同步高亮", cfg.lyricsShowTranslation);
        addToggle(kActSwLyricsBrowsers, L"识别浏览器网页音乐（B站/YouTube/Spotify）", L"关闭时仅识别独立音乐客户端，避免浏览网页视频抢占歌词", cfg.lyricsWhitelistBrowsers);
        swprintf_s(buf, L"%+d ms", cfg.lyricsOffsetMs);
        addSlider(10, L"全局歌词偏移", static_cast<float>(cfg.lyricsOffsetMs + 2000) / 4000.0f, buf);
        addToggle(kActSwNcmCdpSync, L"网易云 9222 毫秒级进度同步（高级）", L"默认关闭；开启将向 cloudmusic.exe 传 --remote-debugging-port=9222", cfg.enableNcmCdpSync);
        addButton(kActBtnClearLyricCache, L"清空本地歌词缓存并重新拉取当前歌曲", false);
        endCard(cardY);
    } else if (tab == 4) {
        std::wstring wpInfo = (cfg.wallpaper.shaderMode == 1)
            ? L"当前：内置 GPU 极光流光着色器"
            : ((cfg.wallpaper.shaderMode == 2)
                ? L"当前：内置 GPU 深海琉光着色器"
                : (cfg.wallpaper.path.empty()
                    ? L"当前：系统默认壁纸"
                    : (L"当前：" + std::filesystem::path(cfg.wallpaper.path).filename().wstring())));
        beginCard(L"原生壁纸引擎（支持 Win11 24H2/25H2）", cardY);
        addToggle(kActSwWall, L"启用壁纸引擎", wpInfo.c_str(), refs.wallpaper ? refs.wallpaper->IsEnabled() : cfg.wallpaper.enabled);
        addSegRow(L"壁纸来源", {
            { kActBtnWallShaderFile,   L"本地图片/视频", cfg.wallpaper.shaderMode == 0 },
            { kActBtnWallShaderAurora, L"极光流光",      cfg.wallpaper.shaderMode == 1 },
            { kActBtnWallShaderOcean,  L"深海琉光",      cfg.wallpaper.shaderMode == 2 }
        });
        addButton(kActBtnPickWall, L"选择静态图片或动态视频壁纸文件...", true);
        addSegRow(L"画面填充", {
            { kActBtnFitFill, L"填充", cfg.wallpaper.fitMode == 0 },
            { kActBtnFitContain, L"适应", cfg.wallpaper.fitMode == 1 },
            { kActBtnFitCenter, L"居中", cfg.wallpaper.fitMode == 2 }
        });
        swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.wallpaper.volume * 100.0f)));
        addSlider(11, L"视频壁纸音量", cfg.wallpaper.volume, buf);
        addToggle(kActSwWallPauseBat, L"笔记本电池供电时自动暂停动态壁纸", L"切回交流电源后自动恢复播放，保护续航", cfg.wallpaper.pauseOnBattery);
        addButton(kActBtnRestoreWall, L"还原系统原壁纸并释放显存", false);
        endCard(cardY);
    } else {
        beginCard(L"全局自定义快捷键（点击按钮后直接按下任意组合键）", cardY);
        addHotkeyRow(0, L"启动台面板",       cfg.hotkeyLauncher);
        addHotkeyRow(1, L"Dock 召出 / 切换", cfg.hotkeyDock);
        addHotkeyRow(2, L"液态玻璃调参浮层", cfg.hotkeyGlassTuner);
        addHotkeyRow(3, L"快捷控制中心",     cfg.hotkeyControlCenter);
        addHotkeyRow(4, L"Vellum 设置中心",  cfg.hotkeySettings);
        addHotkeyRow(5, L"桌面歌词开关",     cfg.hotkeyLyricsToggle);
        addHotkeyRow(6, L"歌词提前 0.2s",    cfg.hotkeyLyricsOffsetMinus);
        addHotkeyRow(7, L"歌词推后 0.2s",    cfg.hotkeyLyricsOffsetPlus);
        endCard(cardY);

        beginCard(L"配置预设备份与数据目录", cardY);
        addButton(kActBtnExport, L"导出配置预设到 JSON 文件...", true);
        addButton(kActBtnImport, L"从 JSON 文件导入配置预设（带事务校验与回滚备份）...", false);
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

    m_isLightTheme = m_ctx->CurrentThemePalette().isLight;
    m_recordingHotkeySlot = -1;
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
    m_ctx->ApplyCaptureAffinity(m_overlayHwnd);

    POINT curPt{};
    GetCursorPos(&curPt);
    HMONITOR hMon = MonitorFromPoint(curPt, MONITOR_DEFAULTTONEAREST);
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
    m_draggingScrollbar = false;
    m_draggingSlider = 0;
    m_recordingHotkeySlot = -1;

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

void SettingsWindow::OnThemePresetChanged(const std::string&) {
    if (!m_ctx) return;
    m_isLightTheme = m_ctx->CurrentThemePalette().isLight;
    if (m_isOpen) {
        RenderNow();
    }
}

void SettingsWindow::OnDisplayChanged() {
    if (m_isOpen && m_overlayHwnd && m_ctx) {
        m_ctx->ApplyCaptureAffinity(m_overlayHwnd);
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
    const ThemePalette pal = m_ctx->CurrentThemePalette();
    const TabLayout layout = BuildTabLayout(m_activeTab, *m_ctx, cfg, m_refs, m_recordingHotkeySlot);
    const float viewH = kWinH - kHeaderH - kFooterH - 12.0f;
    m_maxScrollY = std::max(0.0f, layout.contentHeight - viewH);
    m_scrollY = std::clamp(m_scrollY, 0.0f, m_maxScrollY);

    m_d2dContext->BeginDraw();
    m_d2dContext->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
    m_d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    const D2D1_RECT_F full = D2D1::RectF(0.0f, 0.0f, kWinW, kWinH);
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(full, kCornerRadius, kCornerRadius);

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
        pal.isLight,
        false);

    const bool light = pal.isLight;
    ComPtr<ID2D1SolidColorBrush> veilBrush, sideTintBrush, dividerBrush, rowDivBrush, outerRimBrush;
    ComPtr<ID2D1SolidColorBrush> fgBrush, subBrush, mutedBrush, cardBrush, cardBorderBrush, hoverBrush;
    ComPtr<ID2D1SolidColorBrush> accentBrush, accentSoftBrush, accentBorderBrush, trackBrush, segBgBrush, segActiveBrush, whiteBrush, shadowBrush, okBrush, warnBrush;
    m_d2dContext->CreateSolidColorBrush(
        light ? D2D1::ColorF(0.95f, 0.96f, 0.98f, 0.84f) : D2D1::ColorF(22.0f / 255.0f, 24.0f / 255.0f, 30.0f / 255.0f, 0.82f),
        &veilBrush);
    m_d2dContext->CreateSolidColorBrush(
        light ? D2D1::ColorF(0.86f, 0.89f, 0.94f, 0.42f) : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.24f),
        &sideTintBrush);
    m_d2dContext->CreateSolidColorBrush(
        light ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.09f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f),
        &dividerBrush);
    m_d2dContext->CreateSolidColorBrush(
        light ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.06f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f),
        &rowDivBrush);
    m_d2dContext->CreateSolidColorBrush(pal.outerStroke, &outerRimBrush);
    m_d2dContext->CreateSolidColorBrush(pal.textPrimary, &fgBrush);
    m_d2dContext->CreateSolidColorBrush(pal.textSecondary, &subBrush);
    m_d2dContext->CreateSolidColorBrush(
        light ? D2D1::ColorF(0.18f, 0.22f, 0.28f, 0.62f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.48f),
        &mutedBrush);
    m_d2dContext->CreateSolidColorBrush(
        light ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.54f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.055f),
        &cardBrush);
    m_d2dContext->CreateSolidColorBrush(
        light ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.08f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f),
        &cardBorderBrush);
    m_d2dContext->CreateSolidColorBrush(pal.hoverFill, &hoverBrush);
    m_d2dContext->CreateSolidColorBrush(pal.accent, &accentBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(pal.accent.r, pal.accent.g, pal.accent.b, 0.22f), &accentSoftBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(pal.accent.r, pal.accent.g, pal.accent.b, 0.54f), &accentBorderBrush);
    m_d2dContext->CreateSolidColorBrush(
        light ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.16f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f),
        &trackBrush);
    m_d2dContext->CreateSolidColorBrush(
        light ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.08f) : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.28f),
        &segBgBrush);
    m_d2dContext->CreateSolidColorBrush(
        light ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.88f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f),
        &segActiveBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &whiteBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, light ? 0.16f : 0.34f), &shadowBrush);
    m_d2dContext->CreateSolidColorBrush(light ? D2D1::ColorF(0x059669, 0.98f) : D2D1::ColorF(0x34D399, 0.98f), &okBrush);
    m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.42f, 0.24f, 0.96f), &warnBrush);

    m_d2dContext->FillRoundedRectangle(rr, veilBrush.Get());

    ComPtr<ID2D1RoundedRectangleGeometry> winClip;
    if (ID2D1Factory1* fac = m_ctx->Graphics().D2DFactory();
        fac && SUCCEEDED(fac->CreateRoundedRectangleGeometry(rr, &winClip))) {
        m_d2dContext->PushLayer(D2D1::LayerParameters1(full, winClip.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE), nullptr);
        m_d2dContext->FillRectangle(D2D1::RectF(0.0f, 0.0f, kSidebarW, kWinH), sideTintBrush.Get());
        m_d2dContext->PopLayer();
    }

    m_d2dContext->DrawLine(D2D1::Point2F(kSidebarW, 0.0f), D2D1::Point2F(kSidebarW, kWinH), dividerBrush.Get(), 1.0f);
    m_d2dContext->DrawRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, kWinW - 0.5f, kWinH - 0.5f), kCornerRadius - 0.5f, kCornerRadius - 0.5f),
        outerRimBrush.Get(), 1.0f);

    // 左侧导航栏
    m_d2dContext->DrawTextW(L"Vellum 琉光", 9, m_headerFmt.Get(), D2D1::RectF(20.0f, 16.0f, kSidebarW - 10.0f, 40.0f), fgBrush.Get());
    m_d2dContext->DrawTextW(L"v1.2.0 设置中心", 11, m_labelFmt.Get(), D2D1::RectF(20.0f, 40.0f, kSidebarW - 10.0f, 60.0f), mutedBrush.Get());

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

    // 顶部标题栏
    const wchar_t* curTitle = kTabNames[std::clamp(m_activeTab, 0, kTabCount - 1)];
    m_d2dContext->DrawTextW(curTitle, static_cast<UINT32>(wcslen(curTitle)), m_headerFmt.Get(),
                            D2D1::RectF(kSidebarW + 20.0f, 12.0f, kCloseBtn.left - 12.0f, 44.0f), fgBrush.Get());
    m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(kCloseBtn, 10.0f, 10.0f),
                                       PtInRectF(kCloseBtn, m_mouseDipX, m_mouseDipY) ? hoverBrush.Get() : cardBrush.Get());
    m_d2dContext->DrawTextW(L"×", 1, m_centerFmt.Get(), kCloseBtn, fgBrush.Get());
    m_d2dContext->DrawLine(D2D1::Point2F(kSidebarW + 16.0f, kHeaderH), D2D1::Point2F(kWinW - 16.0f, kHeaderH), dividerBrush.Get(), 0.5f);

    // 可滚动内容区
    const D2D1_RECT_F clipRect = D2D1::RectF(kSidebarW + 2.0f, kHeaderH + 2.0f, kWinW - 14.0f, kWinH - kFooterH);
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
    for (float dy : layout.rowDividers) {
        m_d2dContext->DrawLine(D2D1::Point2F(224.0f, dy), D2D1::Point2F(682.0f, dy), rowDivBrush.Get(), 0.5f);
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
            m_d2dContext->DrawTextW(c.label.c_str(), static_cast<UINT32>(c.label.size()), m_centerFmt.Get(), c.rect,
                                    (c.accent && hov) ? whiteBrush.Get() : fgBrush.Get());
        } else if (c.kind == CtrlKind::SegmentedRow) {
            m_d2dContext->DrawTextW(c.label.c_str(), static_cast<UINT32>(c.label.size()), m_labelFmt.Get(),
                                    D2D1::RectF(c.rect.left + 8.0f, c.rect.top, c.rect.right, c.rect.bottom), fgBrush.Get());
        } else if (c.kind == CtrlKind::HotkeyRow) {
            m_d2dContext->DrawTextW(c.label.c_str(), static_cast<UINT32>(c.label.size()), m_labelFmt.Get(),
                                    D2D1::RectF(c.rect.left + 8.0f, c.rect.top, c.sliderRect.left - 8.0f, c.rect.bottom), fgBrush.Get());
            const bool btnHov = mouseInContent && PtInRectF(c.sliderRect, m_mouseDipX, adjMouseY);
            ID2D1Brush* bg = c.checked ? accentSoftBrush.Get() : (btnHov ? hoverBrush.Get() : segBgBrush.Get());
            ID2D1Brush* bd = c.checked ? accentBrush.Get() : (c.accent ? warnBrush.Get() : cardBorderBrush.Get());
            m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(c.sliderRect, 8.0f, 8.0f), bg);
            m_d2dContext->DrawRoundedRectangle(D2D1::RoundedRect(c.sliderRect, 8.0f, 8.0f), bd, c.checked ? 1.25f : 0.85f);
            m_d2dContext->DrawTextW(c.valueText.c_str(), static_cast<UINT32>(c.valueText.size()), m_centerFmt.Get(), c.sliderRect,
                                    c.checked ? fgBrush.Get() : (c.accent ? warnBrush.Get() : fgBrush.Get()));
        }
    }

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
                                b.active ? fgBrush.Get() : subBrush.Get());
    }

    m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
    m_d2dContext->PopAxisAlignedClip();

    // 可视化可拖拽滚动条（当内容超出可视区时显示）
    if (m_maxScrollY > 1.0f) {
        const float trackTop = kHeaderH + 8.0f;
        const float trackBot = kWinH - kFooterH - 8.0f;
        const float trackH = std::max(24.0f, trackBot - trackTop);
        const float thumbH = std::max(28.0f, trackH * (viewH / std::max(viewH, layout.contentHeight)));
        const float scrollRatio = std::clamp(m_scrollY / m_maxScrollY, 0.0f, 1.0f);
        const float thumbTop = trackTop + scrollRatio * (trackH - thumbH);
        const D2D1_RECT_F trackR = D2D1::RectF(kWinW - 10.0f, trackTop, kWinW - 4.0f, trackBot);
        const D2D1_RECT_F thumbR = D2D1::RectF(kWinW - 10.0f, thumbTop, kWinW - 4.0f, thumbTop + thumbH);
        m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(trackR, 3.0f, 3.0f), rowDivBrush.Get());
        m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(thumbR, 3.0f, 3.0f),
            m_draggingScrollbar ? accentBrush.Get() : trackBrush.Get());
    }

    // 底部动态提示栏（实时显示当前启动台热键而非硬编码）
    if (!m_statusMsg.empty()) {
        m_d2dContext->DrawTextW(m_statusMsg.c_str(), static_cast<UINT32>(m_statusMsg.size()), m_labelFmt.Get(),
                                D2D1::RectF(kSidebarW + 20.0f, kWinH - kFooterH + 4.0f, kWinW - 20.0f, kWinH - 6.0f), okBrush.Get());
    } else {
        const std::wstring foot = L"启动台热键：" + AppContext::FormatHotkeyLabel(cfg.hotkeyLauncher) + L"   ·   支持滚轮与拖拽滚动条";
        m_d2dContext->DrawTextW(foot.c_str(), static_cast<UINT32>(foot.size()), m_labelFmt.Get(),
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
    bool dockChanged = false;
    if (m_draggingSlider == 1) {
        cfg.dockOpacity = 0.35f + t * 0.65f;
        dockChanged = true;
    } else if (m_draggingSlider == 2) {
        cfg.dockCornerRadius = std::round(8.0f + t * 20.0f);
        dockChanged = true;
    } else if (m_draggingSlider == 3) {
        cfg.iconSize = std::round(32.0f + t * 40.0f);
        dockChanged = true;
    } else if (m_draggingSlider == 4) {
        cfg.maxScale = 1.0f + t * 1.0f;
        dockChanged = true;
    } else if (m_draggingSlider == 5) {
        cfg.dockIconSpacing = std::round(4.0f + t * 20.0f);
        dockChanged = true;
    } else if (m_draggingSlider == 6) {
        cfg.dockReach = 1.6f + t * 2.4f;
        dockChanged = true;
    } else if (m_draggingSlider == 7) {
        cfg.dockPositionOffset = std::round(t * 50.0f);
        dockChanged = true;
    } else if (m_draggingSlider == 8) {
        cfg.dockReflectionRatio = std::round(t * 100.0f);
        cfg.dockReflection = cfg.dockReflectionRatio > 0.5f;
        dockChanged = true;
    } else if (m_draggingSlider == 9) {
        cfg.bottomMargin = static_cast<int>(std::lround(t * 48.0f));
        dockChanged = true;
    } else if (m_draggingSlider == 10) {
        const int rawMs = static_cast<int>(std::lround(t * 4000.0f)) - 2000;
        cfg.lyricsOffsetMs = (rawMs / 100) * 100;
        m_ctx->Media().SetLyricsOffsetMs(cfg.lyricsOffsetMs);
    } else if (m_draggingSlider == 11) {
        cfg.wallpaper.volume = t;
        if (m_refs.wallpaper) {
            m_refs.wallpaper->SetVolume(t);
        }
    }
    // 拖拽过程仅更新内存与 GPU 渲染，绝不每次 WM_MOUSEMOVE 落盘，松手后统一 Save()
    if (dockChanged && m_refs.dock) {
        m_refs.dock->ApplyAppearanceConfig(false);
    }
    RenderNow();
}

void SettingsWindow::HandleHotkeyKeyDown(UINT vk) {
    if (m_recordingHotkeySlot < 0 || !m_ctx) return;
    if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || vk == VK_LWIN || vk == VK_RWIN ||
        vk == VK_LSHIFT || vk == VK_RSHIFT || vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_LMENU || vk == VK_RMENU) {
        return;
    }
    const int slot = m_recordingHotkeySlot;
    if (vk == VK_ESCAPE) {
        m_recordingHotkeySlot = -1;
        m_statusMsg = L"已取消热键录制";
        RenderNow();
        return;
    }
    if (vk == VK_BACK || vk == VK_DELETE) {
        m_recordingHotkeySlot = -1;
        m_ctx->SetHotkeyPreset(slot, "off");
        m_statusMsg = L"已禁用该全局热键";
        RenderNow();
        return;
    }

    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
    const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool win = ((GetKeyState(VK_LWIN) & 0x8000) != 0) || ((GetKeyState(VK_RWIN) & 0x8000) != 0);
    const std::string keyTok = VkToSpecToken(vk);
    if (keyTok.empty() || (!ctrl && !alt && !win && !(vk >= VK_F1 && vk <= VK_F12))) {
        m_statusMsg = L"请配合 Ctrl / Alt / Win 或使用 F1-F12 功能键";
        RenderNow();
        return;
    }
    std::string spec;
    if (ctrl)  spec += "ctrl+";
    if (alt)   spec += "alt+";
    if (shift) spec += "shift+";
    if (win)   spec += "win+";
    spec += keyTok;

    m_recordingHotkeySlot = -1;
    m_ctx->SetHotkeyPreset(slot, spec);
    const int st = m_ctx->HotkeyStatus(slot);
    m_statusMsg = (st == 1)
        ? (L"热键已更新为 " + AppContext::FormatHotkeyLabel(spec))
        : L"热键与其他程序冲突，请换一组快捷键";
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
        m_ctx->ConfigMgr().Config().wallpaper.shaderMode = 0;
        m_refs.wallpaper->SetShaderMode(0);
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
    if (!GetOpenFileNameW(&ofn)) {
        return;
    }
    if (!m_ctx->ConfigMgr().ImportFromFile(fileBuf)) {
        m_statusMsg = L"导入失败：JSON 文件损坏或格式非法（当前配置未受影响）";
        RenderNow();
        return;
    }
    const auto cfg = m_ctx->ConfigMgr().Config();
    m_ctx->SetThemePreset(cfg.themePreset);
    m_ctx->SetExcludeFromCapture(cfg.excludeFromCapture);
    m_ctx->SetSystemTaskbarHidden(cfg.hideSystemTaskbar);
    m_ctx->SetUnifiedBarMode(cfg.unifiedBarMode);
    m_ctx->SetBulgeEffect(cfg.bulgeEffect);
    m_ctx->SetWinKeyLucentFirst(cfg.winKeyLucentFirst);
    m_ctx->SetReserveBarWorkArea(cfg.reserveBarWorkArea);
    m_ctx->SetHideSecondaryTaskbars(cfg.hideSecondaryTaskbars);
    DesktopHelper::SetAutoStartEnabled(cfg.autoStart);
    if (m_refs.dock) {
        m_refs.dock->SetEnabled(cfg.dockEnabled);
        m_refs.dock->RebuildItems();
        m_refs.dock->ApplyAppearanceConfig(false);
    }
    if (m_refs.widgets) {
        m_refs.widgets->SetWidgetEnabled(WidgetManager::WidgetId::Clock, cfg.clockWidget.enabled);
        m_refs.widgets->SetWidgetEnabled(WidgetManager::WidgetId::Music, cfg.musicWidget.enabled);
        m_refs.widgets->SetWidgetEnabled(WidgetManager::WidgetId::Lyric, cfg.lyricWidget.enabled);
        m_refs.widgets->SetWidgetEnabled(WidgetManager::WidgetId::SysMonitor, cfg.sysMonitorWidget.enabled);
        m_refs.widgets->SetWidgetEnabled(WidgetManager::WidgetId::Note, cfg.noteWidget.enabled);
        m_refs.widgets->RefreshLyricConfig();
    }
    if (m_refs.wallpaper) {
        m_refs.wallpaper->SetFitMode(cfg.wallpaper.fitMode);
        m_refs.wallpaper->SetVolume(cfg.wallpaper.volume);
        m_refs.wallpaper->SetPauseOnBattery(cfg.wallpaper.pauseOnBattery);
        m_refs.wallpaper->SetShaderMode(cfg.wallpaper.shaderMode);
        if (!cfg.wallpaper.path.empty()) {
            m_refs.wallpaper->SetWallpaperPath(cfg.wallpaper.path);
        }
        m_refs.wallpaper->SetEnabled(cfg.wallpaper.enabled);
    }
    if (m_refs.statusBar) {
        m_refs.statusBar->SetEnabled(cfg.statusBarEnabled);
    }
    WindowPreviewPopup::SetNcmCdpSyncEnabled(cfg.enableNcmCdpSync);
    m_ctx->Media().SetOnlineLyricsEnabled(cfg.onlineLyricsEnabled);
    m_ctx->Media().SetLyricsWhitelistBrowsers(cfg.lyricsWhitelistBrowsers);
    m_ctx->Media().SetLyricsOffsetMs(cfg.lyricsOffsetMs);
    m_ctx->Media().SetNcmCdpSyncEnabled(cfg.enableNcmCdpSync);
    m_ctx->RebindHotKeys();
    m_statusMsg = L"配置预设已完整导入并实时生效";
    RenderNow();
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
                m_recordingHotkeySlot = -1;
                RenderNow();
            }
            return;
        }
    }

    const D2D1_RECT_F clipRect = D2D1::RectF(kSidebarW + 2.0f, kHeaderH + 2.0f, kWinW - 14.0f, kWinH - kFooterH);
    if (!PtInRectF(clipRect, dipX, dipY)) {
        return;
    }
    const float adjY = dipY + m_scrollY;
    const TabLayout layout = BuildTabLayout(m_activeTab, *m_ctx, m_ctx->ConfigMgr().Config(), m_refs, m_recordingHotkeySlot);

    int hitId = kActNone;
    for (const auto& b : layout.segs) {
        if (PtInRectF(b.rect, dipX, adjY)) {
            hitId = b.id;
            break;
        }
    }
    if (hitId == kActNone) {
        for (const auto& c : layout.ctrls) {
            if (c.kind == CtrlKind::HotkeyRow && PtInRectF(c.sliderRect, dipX, adjY)) {
                hitId = c.id;
                break;
            }
            if ((c.kind == CtrlKind::Toggle || c.kind == CtrlKind::Button) && PtInRectF(c.rect, dipX, adjY)) {
                hitId = c.id;
                break;
            }
        }
    }
    if (hitId == kActNone) {
        m_recordingHotkeySlot = -1;
        RenderNow();
        return;
    }

    if (hitId >= kActHotkeySlotBase && hitId < kActHotkeySlotBase + 8) {
        const int slot = hitId - kActHotkeySlotBase;
        m_recordingHotkeySlot = (m_recordingHotkeySlot == slot) ? -1 : slot;
        m_statusMsg = (m_recordingHotkeySlot >= 0) ? L"请按下新快捷键组合（Esc 取消，Backspace/Del 禁用）" : L"已取消热键录制";
        RenderNow();
        return;
    }
    m_recordingHotkeySlot = -1;

    auto& cfg = m_ctx->ConfigMgr().Config();
    switch (hitId) {
    case kActBtnEdgeBottom: cfg.dockEdge = 0; if (m_refs.dock) m_refs.dock->ApplyAppearanceConfig(); RenderNow(); return;
    case kActBtnEdgeTop:    cfg.dockEdge = 1; if (m_refs.dock) m_refs.dock->ApplyAppearanceConfig(); RenderNow(); return;
    case kActBtnEdgeLeft:   cfg.dockEdge = 2; if (m_refs.dock) m_refs.dock->ApplyAppearanceConfig(); RenderNow(); return;
    case kActBtnEdgeRight:  cfg.dockEdge = 3; if (m_refs.dock) m_refs.dock->ApplyAppearanceConfig(); RenderNow(); return;
    case kActBtnPosCenter:  cfg.dockPositionMode = 0; if (m_refs.dock) m_refs.dock->ApplyAppearanceConfig(); RenderNow(); return;
    case kActBtnPosStart:   cfg.dockPositionMode = 1; if (m_refs.dock) m_refs.dock->ApplyAppearanceConfig(); RenderNow(); return;
    case kActBtnPosEnd:     cfg.dockPositionMode = 2; if (m_refs.dock) m_refs.dock->ApplyAppearanceConfig(); RenderNow(); return;
    case kActBtnSaveDockLayout:
        cfg.dockInitialized = true;
        m_statusMsg = m_ctx->ConfigMgr().Save() ? L"Dock 布局已原子写入 config.json" : L"保存 Dock 布局失败";
        RenderNow();
        return;
    case kActSwDock:
        if (m_refs.dock) { m_refs.dock->SetEnabled(!m_refs.dock->IsEnabled()); RenderNow(); }
        return;
    case kActSwDockAutoHide:
        cfg.dockAutoHide = (cfg.dockAutoHide == 0) ? 1 : 0;
        if (m_refs.dock) m_refs.dock->ApplyAppearanceConfig();
        else m_ctx->ConfigMgr().Save();
        RenderNow();
        return;
    case kActSwDockReflection:
        cfg.dockReflection = !cfg.dockReflection;
        if (cfg.dockReflection && cfg.dockReflectionRatio < 5.0f) cfg.dockReflectionRatio = 45.0f;
        if (m_refs.dock) m_refs.dock->ApplyAppearanceConfig();
        else m_ctx->ConfigMgr().Save();
        RenderNow();
        return;
    case kActSwDockShowLaunchpad:
        cfg.dockShowLaunchpad = !cfg.dockShowLaunchpad; m_ctx->ConfigMgr().Save();
        if (m_refs.dock) m_refs.dock->RebuildItems(); RenderNow(); return;
    case kActSwDockShowSettings:
        cfg.dockShowSettings = !cfg.dockShowSettings; m_ctx->ConfigMgr().Save();
        if (m_refs.dock) m_refs.dock->RebuildItems(); RenderNow(); return;
    case kActSwDockShowCC:
        cfg.dockShowControlCenter = !cfg.dockShowControlCenter; m_ctx->ConfigMgr().Save();
        if (m_refs.dock) m_refs.dock->RebuildItems(); RenderNow(); return;
    case kActSwDockShowTrash:
        cfg.dockShowRecycleBin = !cfg.dockShowRecycleBin; m_ctx->ConfigMgr().Save();
        if (m_refs.dock) m_refs.dock->RebuildItems(); RenderNow(); return;
    case kActBtnBarHideOff:   cfg.statusBarAutoHide = 0; m_ctx->ConfigMgr().Save(); RenderNow(); return;
    case kActBtnBarHideEdge:  cfg.statusBarAutoHide = 1; m_ctx->ConfigMgr().Save(); RenderNow(); return;
    case kActBtnBarHideSmart: cfg.statusBarAutoHide = 2; m_ctx->ConfigMgr().Save(); RenderNow(); return;
    case kActSwStatusMetrics:
        cfg.statusBarShowMetrics = !cfg.statusBarShowMetrics;
        m_ctx->ConfigMgr().Save();
        m_ctx->RequestFrame();
        RenderNow();
        return;
    case kActSwClock:
        if (m_refs.widgets) {
            m_refs.widgets->SetWidgetEnabled(WidgetManager::WidgetId::Clock, !m_refs.widgets->IsWidgetEnabled(WidgetManager::WidgetId::Clock));
            RenderNow();
        }
        return;
    case kActSwMusic:
        if (m_refs.widgets) {
            m_refs.widgets->SetWidgetEnabled(WidgetManager::WidgetId::Music, !m_refs.widgets->IsWidgetEnabled(WidgetManager::WidgetId::Music));
            RenderNow();
        }
        return;
    case kActSwLyric:
        if (m_refs.widgets) {
            m_refs.widgets->SetWidgetEnabled(WidgetManager::WidgetId::Lyric, !m_refs.widgets->IsWidgetEnabled(WidgetManager::WidgetId::Lyric));
            RenderNow();
        }
        return;
    case kActSwSysMonitor:
        if (m_refs.widgets) {
            m_refs.widgets->SetWidgetEnabled(WidgetManager::WidgetId::SysMonitor, !m_refs.widgets->IsWidgetEnabled(WidgetManager::WidgetId::SysMonitor));
            RenderNow();
        }
        return;
    case kActSwNote:
        if (m_refs.widgets) {
            m_refs.widgets->SetWidgetEnabled(WidgetManager::WidgetId::Note, !m_refs.widgets->IsWidgetEnabled(WidgetManager::WidgetId::Note));
            RenderNow();
        }
        return;
    case kActBtnResetWidgets:
        if (m_refs.widgets) {
            m_refs.widgets->ResetAllWidgetPositions();
            m_statusMsg = L"全部小组件已复位到当前屏幕默认位置";
            RenderNow();
        }
        return;
    case kActBtnLyricModePv:
    case kActBtnLyricModeBar:
        cfg.lyricMode = (hitId == kActBtnLyricModeBar) ? 1 : 0;
        m_ctx->ConfigMgr().Save();
        if (m_refs.widgets) m_refs.widgets->RefreshLyricConfig();
        m_statusMsg = (cfg.lyricMode == 1) ? L"歌词已切换为「底部可拖拽 KTV 双语字幕」" : L"歌词已切换为「全屏电影级 PV 模式」";
        RenderNow();
        return;
    case kActSwLyricsBrowsers:
        cfg.lyricsWhitelistBrowsers = !cfg.lyricsWhitelistBrowsers;
        m_ctx->Media().SetLyricsWhitelistBrowsers(cfg.lyricsWhitelistBrowsers);
        m_ctx->ConfigMgr().Save();
        RenderNow();
        return;
    case kActSwLyricsTranslation:
        cfg.lyricsShowTranslation = !cfg.lyricsShowTranslation;
        m_ctx->ConfigMgr().Save();
        if (m_refs.widgets) m_refs.widgets->RefreshLyricConfig();
        RenderNow();
        return;
    case kActBtnClearLyricCache:
        m_ctx->Media().ClearLyricsCache();
        m_ctx->Media().ForceRefetchLyrics();
        m_statusMsg = L"已清空本地歌词缓存并触发重新匹配";
        RenderNow();
        return;
    case kActSwWall:
        if (m_refs.wallpaper) {
            if (!m_refs.wallpaper->IsEnabled() && cfg.wallpaper.shaderMode == 0 && cfg.wallpaper.path.empty()) {
                BrowseWallpaperFile();
            } else {
                m_refs.wallpaper->SetEnabled(!m_refs.wallpaper->IsEnabled());
                RenderNow();
            }
        }
        return;
    case kActBtnWallShaderFile:
    case kActBtnWallShaderAurora:
    case kActBtnWallShaderOcean: {
        const int mode = (hitId == kActBtnWallShaderAurora) ? 1 : ((hitId == kActBtnWallShaderOcean) ? 2 : 0);
        cfg.wallpaper.shaderMode = mode;
        m_ctx->ConfigMgr().Save();
        if (m_refs.wallpaper) {
            m_refs.wallpaper->SetShaderMode(mode);
            if (mode > 0 && !m_refs.wallpaper->IsEnabled()) {
                m_refs.wallpaper->SetEnabled(true);
            }
        }
        m_statusMsg = (mode == 1) ? L"已启用内置极光流光动态壁纸" : ((mode == 2) ? L"已启用内置深海琉光动态壁纸" : L"已切换为本地文件壁纸模式");
        RenderNow();
        return;
    }
    case kActSwWallPauseBat:
        cfg.wallpaper.pauseOnBattery = !cfg.wallpaper.pauseOnBattery;
        m_ctx->ConfigMgr().Save();
        if (m_refs.wallpaper) m_refs.wallpaper->SetPauseOnBattery(cfg.wallpaper.pauseOnBattery);
        RenderNow();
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
        if (m_overlayHwnd) m_ctx->ApplyCaptureAffinity(m_overlayHwnd);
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
    case kActSwNcmCdpSync: {
        bool next = !cfg.enableNcmCdpSync;
        m_ctx->SetNcmCdpSyncEnabled(next);
        m_statusMsg = next ? L"已开启网易云 9222 进度同步（重启网易云生效）" : L"已关闭网易云 9222 调试口注入与后台同步";
        RenderNow();
        return;
    }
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
        // 拖拽右侧可视化滚动条
        if (m_maxScrollY > 1.0f && dipX >= kWinW - 14.0f && dipY >= kHeaderH && dipY <= kWinH - kFooterH) {
            m_draggingScrollbar = true;
            m_scrollDragStartY = dipY;
            m_scrollDragStartVal = m_scrollY;
            SetCapture(m_overlayHwnd);
            RenderNow();
            return 0;
        }
        const D2D1_RECT_F clipRect = D2D1::RectF(kSidebarW + 2.0f, kHeaderH + 2.0f, kWinW - 14.0f, kWinH - kFooterH);
        if (m_ctx && PtInRectF(clipRect, dipX, dipY)) {
            const float adjY = dipY + m_scrollY;
            const TabLayout layout = BuildTabLayout(m_activeTab, *m_ctx, m_ctx->ConfigMgr().Config(), m_refs, m_recordingHotkeySlot);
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
        m_draggingScrollbar = false;
        m_draggingSlider = 0;
        return 0;

    case WM_MOUSEMOVE: {
        if (m_draggingWindow) {
            POINT pt{};
            GetCursorPos(&pt);
            m_posX = pt.x - m_dragOffset.x;
            m_posY = pt.y - m_dragOffset.y;
            SyncBounds();
            RenderNow();
            return 0;
        }
        m_mouseDipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
        m_mouseDipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
        if (m_draggingScrollbar && m_maxScrollY > 1.0f) {
            const float trackH = std::max(40.0f, (kWinH - kFooterH - 8.0f) - (kHeaderH + 8.0f) - 28.0f);
            const float deltaY = m_mouseDipY - m_scrollDragStartY;
            m_scrollY = std::clamp(m_scrollDragStartVal + (deltaY / trackH) * m_maxScrollY, 0.0f, m_maxScrollY);
            RenderNow();
            return 0;
        }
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
        if (m_draggingScrollbar) {
            m_draggingScrollbar = false;
            ReleaseCapture();
            RenderNow();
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

    case WM_SYSKEYDOWN:
    case WM_KEYDOWN:
        if (m_recordingHotkeySlot >= 0) {
            HandleHotkeyKeyDown(static_cast<UINT>(wParam));
            return 0;
        }
        if (wParam == VK_ESCAPE) {
            CloseNow();
            return 0;
        }
        if (wParam == VK_NEXT) {
            m_scrollY = std::clamp(m_scrollY + 180.0f, 0.0f, m_maxScrollY);
            RenderNow();
            return 0;
        }
        if (wParam == VK_PRIOR) {
            m_scrollY = std::clamp(m_scrollY - 180.0f, 0.0f, m_maxScrollY);
            RenderNow();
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
