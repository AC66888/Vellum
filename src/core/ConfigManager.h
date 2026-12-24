#pragma once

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
    bool enabled = true;
    bool locked = false;
    int x = -1;
    int y = -1;
};

struct WallpaperConfig {
    bool enabled = false;
    std::wstring path;
    int fitMode = 0; // 0=Fill, 1=Fit, 2=Center
    float volume = 0.0f;
};

struct AiAccountConfig {
    std::wstring id;             // 对应 SecretStore 中的密钥索引，config.json 不存明文 Key
    std::wstring name;           // 显示名称（如 DeepSeek / OpenRouter / Claude Pro / Codex）
    std::wstring preset;         // 预设标识（deepseek / openrouter / siliconflow / oneapi / custom / subscription）
    int mode = 0;                // 0=标准API额度, 1=自定义HTTP+JSONPath, 2=本地JSON桥接, 3=订阅制周期重置追踪
    std::wstring endpointUrl;    // API URL 或本地 JSON 文件路径
    std::wstring authHeader = L"Authorization";
    std::wstring usedPath;       // JSONPath，如 data.used
    std::wstring limitPath;      // JSONPath，如 data.limit
    std::wstring remainPath;     // JSONPath，如 data.remaining
    std::wstring resetPath;      // JSONPath，如 data.reset_at
    std::wstring unit = L"$";    // 单位显示（$ / ¥ / 次 / % / Credits）
    // 订阅制周期重置参数（mode == 3）
    int subCycleHours = 5;       // 5=5小时, 24=每日, 168=每周, 720=每月
    int64_t subAnchorEpoch = 0;  // 周期锚点 Unix 时间戳（秒）
    int subUsedCount = 0;        // 当前周期已用估算次数
    int subLimitCount = 50;      // 当前周期上限估算次数
};

struct MailAccountConfig {
    std::wstring id;             // 对应 SecretStore 中的授权码索引，config.json 不存明文密码
    std::wstring label;          // 如 QQ 邮箱 / Gmail / Outlook
    std::wstring imapHost;       // 如 imap.qq.com
    int imapPort = 993;
    std::wstring email;          // 邮箱账号
    std::wstring webmailUrl;     // 点击通知打开的收件箱地址
};

struct AppConfig {
    bool dockEnabled = true;
    bool statusBarEnabled = true;
    bool islandEnabled = true;
    bool islandPinned = false;
    float islandScale = 1.0f;           // 0.8-1.4，灵动岛整体缩放
    int islandOLEDShift = 0;            // 0=关 1=开（防烧屏像素偏移）
    int islandOcclusionAvoid = 1;       // 浏览器最大化贴顶时自动收为极简条
    int islandEdge = 0;                 // 0=上 1=下 2=左 3=右（灵动岛贴哪条边）
    int islandShowClock = 1;            // 收起态常驻槽位：时间
    int islandShowBattery = 1;          // 收起态常驻槽位：电量
    int islandShowLyric = 1;            // 收起态常驻槽位：实时歌词（无歌词回退歌名）
    std::string islandSlotOrder = "mail,focus,music,clock";  // 收起态槽位优先级顺序
    std::vector<std::string> launcherOrder;                  // 启动台自定义顺序（launchPath UTF-8）
    std::vector<std::string> taskbarOrder;                   // 状态栏左岛应用自定义顺序（归一化路径 UTF-8）
    bool islandPetEnabled = true;
    bool onlineLyricsEnabled = true;
    int aiRefreshMinutes = 5;
    int mailRefreshMinutes = 3;
    float dockOpacity = 1.0f;
    float dockCornerRadius = 20.0f;
    float iconSize = 48.0f;
    float maxScale = 1.45f;
    int bottomMargin = 12;

    // Dock 停靠位置与外观（参数范围对齐 Lume Desktop）
    int dockEdge = 0;                  // 0=底部 1=顶部 2=左侧 3=右侧
    int dockPositionMode = 0;          // 0=居中 1=靠左 2=靠右
    float dockPositionOffset = 0.0f;   // 0-50，向中心方向偏移的百分比
    float dockIconSpacing = 10.0f;     // 4-24 DIP，图标间距
    float dockReach = 2.8f;            // 1.6-4.0，悬停放大影响半径系数
    int dockAutoHide = 0;               // 1=贴边自动隐藏，鼠标移到屏幕边缘召出（Lume SummonMode）
    bool dockReflection = false;       // 图标倒影
    float dockReflectionRatio = 50.0f; // 0-100，倒影可见比例
    bool autoStart = false;
    bool hideSystemTaskbar = false;
    // Lucent 风格融合体验配置
    std::string themePreset = "frost";       // frost / deep_teal / obsidian / sand / clear
    bool unifiedBarMode = true;              // 单条悬浮融合胶囊底栏（自动收起冗余 Dock）
    bool bulgeEffect = true;                 // 液态玻璃悬停局部凸起折射
    bool excludeFromCapture = false;         // 录屏隐藏（WDA_EXCLUDEFROMCAPTURE）
    bool winKeyLucentFirst = false;          // 默认不拦截 Win 键，保持原生开始菜单与启动台完全独立
    bool dockShowLaunchpad = true;
    bool dockShowSettings = true;
    bool dockShowControlCenter = true;
    bool dockShowRecycleBin = true;
    bool dockInitialized = false;            // 仅首次无配置时初始化默认 Dock 项，绝不被状态栏覆盖
    std::vector<DockAppItem> pinnedApps;     // 持久化键：dock_pinned_apps
    std::vector<DockAppItem> pinnedFolders;
    std::vector<std::string> winbarPinnedApps; // 持久化键：winbar_pinned_apps（与 Dock 完全解耦）
    WidgetConfig clockWidget;
    WidgetConfig musicWidget;
    WidgetConfig lyricWidget;
    std::wstring weatherCity;
    double weatherLat = 0.0;
    double weatherLon = 0.0;
    bool weatherHasCoords = false;
    WallpaperConfig wallpaper;
    std::vector<AiAccountConfig> aiAccounts;
    std::vector<MailAccountConfig> mailAccounts;
};

class ConfigManager {
public:
    ConfigManager() = default;

    bool Load();
    bool Save() const;
    bool ExportToFile(const std::wstring& destPath) const;
    bool ImportFromFile(const std::wstring& srcPath);

    AppConfig& Config() { return m_config; }
    const AppConfig& Config() const { return m_config; }
    const std::wstring& ConfigPath() const { return m_configPath; }

    static std::string WideToUtf8(const std::wstring& w);
    static std::wstring Utf8ToWide(const std::string& s);

private:
    void SeedDefaultApps();

    std::wstring m_configPath;
    AppConfig m_config;
};

} // namespace lg
