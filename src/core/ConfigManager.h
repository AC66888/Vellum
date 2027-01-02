#pragma once

#include <climits>
#include <string>
#include <vector>

namespace lg {

struct DockAppItem {
    std::wstring name;
    std::wstring path;
    std::wstring args;
    std::wstring iconPath;
    int iconIndex = 0;
};

struct WidgetConfig {
    static constexpr int kUnsetPos = INT_MIN;

    bool enabled = true;
    bool locked = false;
    bool hasSavedPos = false;
    int x = kUnsetPos;
    int y = kUnsetPos;
    float scale = 1.0f;
    float opacity = 1.0f;
};

struct WallpaperConfig {
    bool enabled = false;
    std::wstring path;
    int fitMode = 0;           // 0=Fill, 1=Fit, 2=Center
    float volume = 0.0f;
    bool pauseOnBattery = true;
    int shaderMode = 0;        // 0=文件模式, 1=内置HLSL极光流光, 2=内置HLSL深海琉光
};

struct AppConfig {
    int schemaVersion = 2;

    bool dockEnabled = true;
    bool statusBarEnabled = true;

    std::vector<std::string> launcherOrder;       // 启动台自定义顺序（launchPath UTF-8）
    std::vector<std::string> taskbarOrder;        // 状态栏应用自定义顺序（归一化路径 UTF-8）
    bool onlineLyricsEnabled = true;
    bool enableNcmCdpSync = false;                // 默认关闭：显式开启才向网易云注入 --remote-debugging-port=9222 并同步进度
    bool lyricsWhitelistBrowsers = false;         // 允许浏览器音乐网页/本地播放器显示歌词
    bool lyricsShowTranslation = true;            // 优先显示双语翻译歌词
    int lyricsOffsetMs = 0;                       // 歌词时间轴微调 (-5000..+5000 ms)
    int lyricMode = 0;                            // 0=全屏电影PV, 1=桌面底部双行KTV字幕
    int lyricMood = 0;                            // 持久化花体风格 (0..4)

    float dockOpacity = 1.0f;
    float dockCornerRadius = 20.0f;
    float iconSize = 48.0f;
    float maxScale = 1.45f;
    int bottomMargin = 12;

    // Dock 停靠位置与外观
    int dockEdge = 0;                  // 0=底部 1=顶部 2=左侧 3=右侧
    int dockPositionMode = 0;          // 0=居中 1=靠左 2=靠右
    float dockPositionOffset = 0.0f;   // 0-50，向中心方向偏移的百分比
    float dockIconSpacing = 10.0f;     // 4-24 DIP，图标间距
    float dockReach = 2.8f;            // 1.6-4.0，悬停放大影响半径系数
    int dockAutoHide = 0;              // 1=贴边自动隐藏，鼠标移到屏幕边缘召出
    bool dockReflection = false;       // 图标倒影
    float dockReflectionRatio = 50.0f; // 0-100，倒影可见比例

    bool autoStart = false;
    bool hideSystemTaskbar = false;
    bool reserveBarWorkArea = true;    // 隐藏主屏原生任务栏时，保留底栏高度作为工作区安全边距（防止最大化窗口底部被遮挡）
    bool hideSecondaryTaskbars = false;// 默认 false：多显示器副屏保留 Windows 原生任务栏
    int statusBarAutoHide = 0;         // 0=常显 1=贴边自动隐藏 2=智能避让(Intellihide)
    bool statusBarShowMetrics = false; // 融合底栏显示 CPU/RAM 迷你状态胶囊
    bool statusBarSecondaryMonitors = false; // 副屏独立液态玻璃底栏

    // 融合体验与外观配置
    std::string themePreset = "frost";       // frost / deep_teal / obsidian / sand / clear
    bool unifiedBarMode = true;              // 单条悬浮融合胶囊底栏
    bool bulgeEffect = true;                 // 液态玻璃悬停局部凸起折射
    bool excludeFromCapture = false;         // 录屏隐藏（WDA_EXCLUDEFROMCAPTURE）
    bool winKeyLucentFirst = false;          // 默认不拦截 Win 键，保持原生开始菜单与启动台独立

    // 全局热键（支持任意组合键如 ctrl+alt+space / win+shift+l / off）
    std::string hotkeyLauncher = "alt+space";
    std::string hotkeyDock = "win+insert";
    std::string hotkeyGlassTuner = "ctrl+shift+g";
    std::string hotkeyControlCenter = "off";
    std::string hotkeySettings = "off";
    std::string hotkeyLyricsToggle = "off";
    std::string hotkeyLyricsOffsetMinus = "off";
    std::string hotkeyLyricsOffsetPlus = "off";

    bool dockShowLaunchpad = true;
    bool dockShowSettings = true;
    bool dockShowControlCenter = true;
    bool dockShowRecycleBin = true;
    bool dockInitialized = false;
    std::vector<DockAppItem> pinnedApps;          // 持久化键：dock_pinned_apps
    std::vector<DockAppItem> pinnedFolders;
    std::vector<std::string> winbarPinnedApps;    // 持久化键：winbar_pinned_apps

    WidgetConfig clockWidget;
    WidgetConfig musicWidget;
    WidgetConfig lyricWidget;
    WidgetConfig sysMonitorWidget{ false, false, false, WidgetConfig::kUnsetPos, WidgetConfig::kUnsetPos, 1.0f, 1.0f };
    WidgetConfig noteWidget{ false, false, false, WidgetConfig::kUnsetPos, WidgetConfig::kUnsetPos, 1.0f, 1.0f };
    bool clockShowSeconds = true;
    bool clockUse12Hour = false;
    bool musicShowLyrics = true;
    std::wstring noteText = L"双击或右键编辑便签\n· 支持番茄钟计时";

    std::wstring weatherCity;
    double weatherLat = 0.0;
    double weatherLon = 0.0;
    bool weatherHasCoords = false;
    WallpaperConfig wallpaper;
};

class ConfigManager {
public:
    ConfigManager() = default;

    bool Load();
    bool LoadFromPath(const std::wstring& path);
    bool Save() const;
    bool ExportToFile(const std::wstring& destPath) const;
    bool ImportFromFile(const std::wstring& srcPath);

    AppConfig& Config() { return m_config; }
    const AppConfig& Config() const { return m_config; }
    const std::wstring& ConfigPath() const { return m_configPath; }

    static std::string WideToUtf8(const std::wstring& w);
    static std::wstring Utf8ToWide(const std::string& s);

private:
    bool ParseFromPath(const std::wstring& path, AppConfig& outCfg) const;
    void SeedDefaultApps(AppConfig& cfg) const;

    std::wstring m_configPath;
    AppConfig m_config;
};

} // namespace lg
