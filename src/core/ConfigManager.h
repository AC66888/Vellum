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
    std::wstring name;           // 显示名称（如 Claude / Codex / Gemini / Antigravity / DSH / Muse）
    std::wstring preset;         // 预设标识
    int mode = 0;                // 0=标准API额度, 1=自定义HTTP+JSONPath, 2=本地JSON桥接
    std::wstring endpointUrl;    // API URL 或本地 JSON 文件路径
    std::wstring authHeader = L"Authorization";
    std::wstring usedPath;       // JSONPath，如 data.used
    std::wstring limitPath;      // JSONPath，如 data.limit
    std::wstring remainPath;     // JSONPath，如 data.remaining
    std::wstring resetPath;      // JSONPath，如 data.reset_at
    std::wstring unit = L"$";    // 单位显示（$ / 次 / % / Credits）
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
    bool islandPetEnabled = true;
    bool onlineLyricsEnabled = true;
    int aiRefreshMinutes = 5;
    int mailRefreshMinutes = 3;
    float dockOpacity = 1.0f;
    float dockCornerRadius = 20.0f;
    float iconSize = 48.0f;
    float maxScale = 1.45f;
    int bottomMargin = 12;
    bool autoStart = false;
    bool hideSystemTaskbar = false;
    bool dockShowLaunchpad = true;
    bool dockShowSettings = true;
    bool dockShowControlCenter = true;
    bool dockShowRecycleBin = true;
    std::vector<DockAppItem> pinnedApps;
    std::vector<DockAppItem> pinnedFolders;
    WidgetConfig clockWidget;
    WidgetConfig musicWidget;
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
