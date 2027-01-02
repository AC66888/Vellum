#include "core/ConfigManager.h"
#include "core/AppPaths.h"

#include <windows.h>
#include <shlwapi.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <filesystem>
#include <fstream>

namespace lg {

using json = nlohmann::json;

namespace {

bool ReadBool(const json& obj, const char* key, bool fallback) {
    auto it = obj.find(key);
    if (it != obj.end() && it->is_boolean()) {
        return it->get<bool>();
    }
    return fallback;
}

int ReadInt(const json& obj, const char* key, int fallback) {
    auto it = obj.find(key);
    if (it != obj.end() && it->is_number()) {
        return static_cast<int>(it->get<double>());
    }
    return fallback;
}

float ReadFloat(const json& obj, const char* key, float fallback) {
    auto it = obj.find(key);
    if (it != obj.end() && it->is_number()) {
        return static_cast<float>(it->get<double>());
    }
    return fallback;
}

double ReadDouble(const json& obj, const char* key, double fallback) {
    auto it = obj.find(key);
    if (it != obj.end() && it->is_number()) {
        return it->get<double>();
    }
    return fallback;
}

std::string ReadString(const json& obj, const char* key, const std::string& fallback) {
    auto it = obj.find(key);
    if (it != obj.end() && it->is_string()) {
        return it->get<std::string>();
    }
    return fallback;
}

} // namespace

std::string ConfigManager::WideToUtf8(const std::wstring& w) {
    if (w.empty()) {
        return {};
    }
    int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring ConfigManager::Utf8ToWide(const std::string& s) {
    if (s.empty()) {
        return {};
    }
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

bool ConfigManager::Load() {
    return LoadFromPath(AppPaths::GetConfigPath().wstring());
}

bool ConfigManager::ParseFromPath(const std::wstring& path, AppConfig& outCfg) const {
    outCfg = AppConfig{};
    std::ifstream ifs(std::filesystem::path(path), std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }

    json j = json::parse(ifs);
    if (!j.is_object()) {
        return false;
    }

    outCfg.schemaVersion = std::max(2, ReadInt(j, "schemaVersion", 1));
    outCfg.dockEnabled = ReadBool(j, "dockEnabled", true);
    outCfg.statusBarEnabled = ReadBool(j, "statusBarEnabled", true);

    outCfg.launcherOrder.clear();
    if (j.contains("launcherOrder") && j["launcherOrder"].is_array()) {
        for (const auto& v : j["launcherOrder"]) {
            if (v.is_string()) {
                outCfg.launcherOrder.push_back(v.get<std::string>());
            }
        }
    }

    outCfg.taskbarOrder.clear();
    outCfg.winbarPinnedApps.clear();
    const char* wbKey = j.contains("winbar_pinned_apps") ? "winbar_pinned_apps" : "taskbarOrder";
    if (j.contains(wbKey) && j[wbKey].is_array()) {
        for (const auto& v : j[wbKey]) {
            if (v.is_string()) {
                const std::string s = v.get<std::string>();
                outCfg.taskbarOrder.push_back(s);
                outCfg.winbarPinnedApps.push_back(s);
            }
        }
    }

    outCfg.onlineLyricsEnabled = ReadBool(j, "onlineLyricsEnabled", true);
    outCfg.enableNcmCdpSync = ReadBool(j, "enableNcmCdpSync", false);
    outCfg.lyricsWhitelistBrowsers = ReadBool(j, "lyricsWhitelistBrowsers", false);
    outCfg.lyricsShowTranslation = ReadBool(j, "lyricsShowTranslation", true);
    outCfg.lyricsOffsetMs = std::clamp(ReadInt(j, "lyricsOffsetMs", 0), -5000, 5000);
    outCfg.lyricMode = std::clamp(ReadInt(j, "lyricMode", 0), 0, 1);
    outCfg.lyricMood = std::clamp(ReadInt(j, "lyricMood", 0), 0, 4);

    outCfg.dockOpacity = std::clamp(ReadFloat(j, "dockOpacity", 1.0f), 0.35f, 1.0f);
    outCfg.dockCornerRadius = std::clamp(ReadFloat(j, "dockCornerRadius", 20.0f), 8.0f, 32.0f);
    outCfg.iconSize = std::clamp(ReadFloat(j, "iconSize", 48.0f), 32.0f, 72.0f);
    outCfg.maxScale = std::clamp(ReadFloat(j, "maxScale", 1.45f), 1.0f, 2.0f);
    outCfg.bottomMargin = std::clamp(ReadInt(j, "bottomMargin", 12), 0, 64);
    outCfg.dockEdge = std::clamp(ReadInt(j, "dockEdge", 0), 0, 3);
    outCfg.dockPositionMode = std::clamp(ReadInt(j, "dockPositionMode", 0), 0, 2);
    outCfg.dockPositionOffset = std::clamp(ReadFloat(j, "dockPositionOffset", 0.0f), 0.0f, 50.0f);
    outCfg.dockIconSpacing = std::clamp(ReadFloat(j, "dockIconSpacing", 10.0f), 4.0f, 24.0f);
    outCfg.dockReach = std::clamp(ReadFloat(j, "dockReach", 2.8f), 1.6f, 4.0f);
    outCfg.dockAutoHide = std::clamp(ReadInt(j, "dockAutoHide", 0), 0, 1);
    outCfg.dockReflection = ReadBool(j, "dockReflection", false);
    outCfg.dockReflectionRatio = std::clamp(ReadFloat(j, "dockReflectionRatio", 50.0f), 0.0f, 100.0f);

    outCfg.autoStart = ReadBool(j, "autoStart", false);
    outCfg.hideSystemTaskbar = ReadBool(j, "hideSystemTaskbar", false);
    outCfg.reserveBarWorkArea = ReadBool(j, "reserveBarWorkArea", true);
    outCfg.hideSecondaryTaskbars = ReadBool(j, "hideSecondaryTaskbars", false);
    outCfg.statusBarAutoHide = std::clamp(ReadInt(j, "statusBarAutoHide", 0), 0, 2);
    outCfg.statusBarShowMetrics = ReadBool(j, "statusBarShowMetrics", false);
    outCfg.statusBarSecondaryMonitors = ReadBool(j, "statusBarSecondaryMonitors", false);

    outCfg.themePreset = ReadString(j, "themePreset", "frost");
    outCfg.unifiedBarMode = ReadBool(j, "unifiedBarMode", true);
    outCfg.bulgeEffect = ReadBool(j, "bulgeEffect", true);
    outCfg.excludeFromCapture = ReadBool(j, "excludeFromCapture", false);
    outCfg.winKeyLucentFirst = ReadBool(j, "winKeyLucentFirst", false);

    outCfg.hotkeyLauncher = ReadString(j, "hotkeyLauncher", "alt+space");
    outCfg.hotkeyDock = ReadString(j, "hotkeyDock", "win+insert");
    outCfg.hotkeyGlassTuner = ReadString(j, "hotkeyGlassTuner", "ctrl+shift+g");
    outCfg.hotkeyControlCenter = ReadString(j, "hotkeyControlCenter", "off");
    outCfg.hotkeySettings = ReadString(j, "hotkeySettings", "off");
    outCfg.hotkeyLyricsToggle = ReadString(j, "hotkeyLyricsToggle", "off");
    outCfg.hotkeyLyricsOffsetMinus = ReadString(j, "hotkeyLyricsOffsetMinus", "off");
    outCfg.hotkeyLyricsOffsetPlus = ReadString(j, "hotkeyLyricsOffsetPlus", "off");

    outCfg.dockShowLaunchpad = ReadBool(j, "dockShowLaunchpad", true);
    outCfg.dockShowSettings = ReadBool(j, "dockShowSettings", true);
    outCfg.dockShowControlCenter = ReadBool(j, "dockShowControlCenter", true);
    outCfg.dockShowRecycleBin = ReadBool(j, "dockShowRecycleBin", true);
    outCfg.dockInitialized = ReadBool(j, "dock_initialized", false);

    outCfg.pinnedApps.clear();
    const char* dockKey = j.contains("dock_pinned_apps") ? "dock_pinned_apps" : "pinnedApps";
    if (j.contains(dockKey) && j[dockKey].is_array()) {
        outCfg.dockInitialized = true;
        for (const auto& item : j[dockKey]) {
            if (!item.is_object()) continue;
            DockAppItem app;
            app.name = Utf8ToWide(ReadString(item, "name", ""));
            app.path = Utf8ToWide(ReadString(item, "path", ""));
            app.args = Utf8ToWide(ReadString(item, "args", ""));
            app.iconPath = Utf8ToWide(ReadString(item, "iconPath", ""));
            app.iconIndex = ReadInt(item, "iconIndex", 0);
            if (!app.path.empty()) {
                outCfg.pinnedApps.push_back(std::move(app));
            }
        }
    } else if (!outCfg.dockInitialized) {
        SeedDefaultApps(outCfg);
        outCfg.dockInitialized = true;
    }

    outCfg.pinnedFolders.clear();
    if (j.contains("pinnedFolders") && j["pinnedFolders"].is_array()) {
        for (const auto& item : j["pinnedFolders"]) {
            if (!item.is_object()) continue;
            DockAppItem folder;
            folder.name = Utf8ToWide(ReadString(item, "name", ""));
            folder.path = Utf8ToWide(ReadString(item, "path", ""));
            folder.iconPath = Utf8ToWide(ReadString(item, "iconPath", ""));
            folder.iconIndex = ReadInt(item, "iconIndex", 0);
            if (!folder.path.empty()) {
                outCfg.pinnedFolders.push_back(std::move(folder));
            }
        }
    } else {
        wchar_t dlPath[MAX_PATH]{};
        if (ExpandEnvironmentStringsW(L"%USERPROFILE%\\Downloads", dlPath, MAX_PATH) > 0 && PathFileExistsW(dlPath)) {
            DockAppItem dl;
            dl.name = L"下载";
            dl.path = dlPath;
            outCfg.pinnedFolders.push_back(std::move(dl));
        }
    }

    if (j.contains("widgets") && j["widgets"].is_object()) {
        const auto& w = j["widgets"];
        auto loadWidget = [](const json& obj, WidgetConfig& cfg, bool defaultEnabled) {
            cfg.enabled = ReadBool(obj, "enabled", defaultEnabled);
            cfg.locked = ReadBool(obj, "locked", false);
            const bool explicitHas = obj.contains("hasSavedPos") && obj["hasSavedPos"].is_boolean();
            const int x = ReadInt(obj, "x", WidgetConfig::kUnsetPos);
            const int y = ReadInt(obj, "y", WidgetConfig::kUnsetPos);
            if (explicitHas) {
                cfg.hasSavedPos = obj["hasSavedPos"].get<bool>() &&
                                  x != WidgetConfig::kUnsetPos && y != WidgetConfig::kUnsetPos;
            } else {
                // 兼容旧版配置：旧版用 -1 表示未定位，但允许主屏左/上方负坐标（仅严格 -1,-1 视为未设置）
                cfg.hasSavedPos = (x != WidgetConfig::kUnsetPos && y != WidgetConfig::kUnsetPos && !(x == -1 && y == -1));
            }
            cfg.x = cfg.hasSavedPos ? x : WidgetConfig::kUnsetPos;
            cfg.y = cfg.hasSavedPos ? y : WidgetConfig::kUnsetPos;
            cfg.scale = std::clamp(ReadFloat(obj, "scale", 1.0f), 0.75f, 1.50f);
            cfg.opacity = std::clamp(ReadFloat(obj, "opacity", 1.0f), 0.40f, 1.0f);
        };
        if (w.contains("clock") && w["clock"].is_object()) {
            loadWidget(w["clock"], outCfg.clockWidget, true);
        }
        if (w.contains("music") && w["music"].is_object()) {
            loadWidget(w["music"], outCfg.musicWidget, true);
        }
        if (w.contains("lyric") && w["lyric"].is_object()) {
            loadWidget(w["lyric"], outCfg.lyricWidget, true);
        }
        if (w.contains("sysMonitor") && w["sysMonitor"].is_object()) {
            loadWidget(w["sysMonitor"], outCfg.sysMonitorWidget, false);
        }
        if (w.contains("note") && w["note"].is_object()) {
            loadWidget(w["note"], outCfg.noteWidget, false);
        }
    }

    const json* wObj = (j.contains("widgets") && j["widgets"].is_object()) ? &j["widgets"] : nullptr;
    outCfg.clockShowSeconds = j.contains("clockShowSeconds") ? ReadBool(j, "clockShowSeconds", true)
                            : (wObj ? ReadBool(*wObj, "clockShowSeconds", true) : true);
    outCfg.clockUse12Hour = j.contains("clockUse12Hour") ? ReadBool(j, "clockUse12Hour", false)
                          : (wObj ? ReadBool(*wObj, "clockUse12Hour", false) : false);
    outCfg.musicShowLyrics = j.contains("musicShowLyrics") ? ReadBool(j, "musicShowLyrics", true)
                           : (wObj ? ReadBool(*wObj, "musicShowLyrics", true) : true);
    if (j.contains("noteText") && j["noteText"].is_string()) {
        outCfg.noteText = Utf8ToWide(j["noteText"].get<std::string>());
    } else if (wObj && wObj->contains("noteText") && (*wObj)["noteText"].is_string()) {
        outCfg.noteText = Utf8ToWide((*wObj)["noteText"].get<std::string>());
    }

    outCfg.weatherCity = Utf8ToWide(ReadString(j, "weatherCity", ""));
    outCfg.weatherLat = ReadDouble(j, "weatherLat", 0.0);
    outCfg.weatherLon = ReadDouble(j, "weatherLon", 0.0);
    outCfg.weatherHasCoords = ReadBool(j, "weatherHasCoords", false);

    if (j.contains("wallpaper") && j["wallpaper"].is_object()) {
        const auto& wp = j["wallpaper"];
        outCfg.wallpaper.enabled = ReadBool(wp, "enabled", false);
        outCfg.wallpaper.path = Utf8ToWide(ReadString(wp, "path", ""));
        outCfg.wallpaper.fitMode = std::clamp(ReadInt(wp, "fitMode", 0), 0, 2);
        outCfg.wallpaper.volume = std::clamp(ReadFloat(wp, "volume", 0.0f), 0.0f, 1.0f);
        outCfg.wallpaper.pauseOnBattery = ReadBool(wp, "pauseOnBattery", true);
        outCfg.wallpaper.shaderMode = std::clamp(ReadInt(wp, "shaderMode", 0), 0, 2);
    }

    return true;
}

bool ConfigManager::LoadFromPath(const std::wstring& path) {
    m_config = AppConfig{};
    m_configPath = path;
    if (m_configPath.empty()) {
        return false;
    }

    std::error_code ec;
    const auto parent = std::filesystem::path(m_configPath).parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
    }

    if (!std::filesystem::exists(std::filesystem::path(m_configPath), ec)) {
        SeedDefaultApps(m_config);
        Save();
        return true;
    }

    try {
        AppConfig parsed;
        if (!ParseFromPath(m_configPath, parsed)) {
            throw std::runtime_error("invalid root config object");
        }
        m_config = std::move(parsed);
        return true;
    } catch (...) {
        // 损坏的配置文件备份为 .invalid，再安全回落到默认值
        const std::wstring invalidPath = m_configPath + L".invalid";
        MoveFileExW(m_configPath.c_str(), invalidPath.c_str(), MOVEFILE_REPLACE_EXISTING);
        m_config = AppConfig{};
        SeedDefaultApps(m_config);
        Save();
        return false;
    }
}

bool ConfigManager::Save() const {
    if (m_configPath.empty()) {
        return false;
    }

    json j;
    j["schemaVersion"] = 2;
    j["dockEnabled"] = m_config.dockEnabled;
    j["statusBarEnabled"] = m_config.statusBarEnabled;
    j["launcherOrder"] = m_config.launcherOrder;
    j["taskbarOrder"] = m_config.taskbarOrder;
    j["onlineLyricsEnabled"] = m_config.onlineLyricsEnabled;
    j["enableNcmCdpSync"] = m_config.enableNcmCdpSync;
    j["lyricsWhitelistBrowsers"] = m_config.lyricsWhitelistBrowsers;
    j["lyricsShowTranslation"] = m_config.lyricsShowTranslation;
    j["lyricsOffsetMs"] = m_config.lyricsOffsetMs;
    j["lyricMode"] = m_config.lyricMode;
    j["lyricMood"] = m_config.lyricMood;
    j["dockOpacity"] = m_config.dockOpacity;
    j["dockCornerRadius"] = m_config.dockCornerRadius;
    j["iconSize"] = m_config.iconSize;
    j["maxScale"] = m_config.maxScale;
    j["bottomMargin"] = m_config.bottomMargin;
    j["dockEdge"] = m_config.dockEdge;
    j["dockPositionMode"] = m_config.dockPositionMode;
    j["dockPositionOffset"] = m_config.dockPositionOffset;
    j["dockIconSpacing"] = m_config.dockIconSpacing;
    j["dockReach"] = m_config.dockReach;
    j["dockAutoHide"] = m_config.dockAutoHide;
    j["dockReflection"] = m_config.dockReflection;
    j["dockReflectionRatio"] = m_config.dockReflectionRatio;
    j["autoStart"] = m_config.autoStart;
    j["hideSystemTaskbar"] = m_config.hideSystemTaskbar;
    j["reserveBarWorkArea"] = m_config.reserveBarWorkArea;
    j["hideSecondaryTaskbars"] = m_config.hideSecondaryTaskbars;
    j["statusBarAutoHide"] = m_config.statusBarAutoHide;
    j["statusBarShowMetrics"] = m_config.statusBarShowMetrics;
    j["statusBarSecondaryMonitors"] = m_config.statusBarSecondaryMonitors;
    j["themePreset"] = m_config.themePreset;
    j["unifiedBarMode"] = m_config.unifiedBarMode;
    j["bulgeEffect"] = m_config.bulgeEffect;
    j["excludeFromCapture"] = m_config.excludeFromCapture;
    j["winKeyLucentFirst"] = m_config.winKeyLucentFirst;
    j["hotkeyLauncher"] = m_config.hotkeyLauncher;
    j["hotkeyDock"] = m_config.hotkeyDock;
    j["hotkeyGlassTuner"] = m_config.hotkeyGlassTuner;
    j["hotkeyControlCenter"] = m_config.hotkeyControlCenter;
    j["hotkeySettings"] = m_config.hotkeySettings;
    j["hotkeyLyricsToggle"] = m_config.hotkeyLyricsToggle;
    j["hotkeyLyricsOffsetMinus"] = m_config.hotkeyLyricsOffsetMinus;
    j["hotkeyLyricsOffsetPlus"] = m_config.hotkeyLyricsOffsetPlus;
    j["dockShowLaunchpad"] = m_config.dockShowLaunchpad;
    j["dockShowSettings"] = m_config.dockShowSettings;
    j["dockShowControlCenter"] = m_config.dockShowControlCenter;
    j["dockShowRecycleBin"] = m_config.dockShowRecycleBin;
    j["dock_initialized"] = true;
    j["winbar_pinned_apps"] = m_config.taskbarOrder;

    json arr = json::array();
    for (const auto& app : m_config.pinnedApps) {
        arr.push_back({
            { "name", WideToUtf8(app.name) },
            { "path", WideToUtf8(app.path) },
            { "args", WideToUtf8(app.args) },
            { "iconPath", WideToUtf8(app.iconPath) },
            { "iconIndex", app.iconIndex }
        });
    }
    j["dock_pinned_apps"] = std::move(arr);

    json folderArr = json::array();
    for (const auto& f : m_config.pinnedFolders) {
        folderArr.push_back({
            { "name", WideToUtf8(f.name) },
            { "path", WideToUtf8(f.path) },
            { "iconPath", WideToUtf8(f.iconPath) },
            { "iconIndex", f.iconIndex }
        });
    }
    j["pinnedFolders"] = std::move(folderArr);

    auto serializeWidget = [](const WidgetConfig& cfg) {
        return json{
            { "enabled", cfg.enabled },
            { "locked", cfg.locked },
            { "hasSavedPos", cfg.hasSavedPos },
            { "x", cfg.hasSavedPos ? cfg.x : -1 },
            { "y", cfg.hasSavedPos ? cfg.y : -1 },
            { "scale", cfg.scale },
            { "opacity", cfg.opacity }
        };
    };
    j["widgets"] = {
        { "clock", serializeWidget(m_config.clockWidget) },
        { "music", serializeWidget(m_config.musicWidget) },
        { "lyric", serializeWidget(m_config.lyricWidget) },
        { "sysMonitor", serializeWidget(m_config.sysMonitorWidget) },
        { "note", serializeWidget(m_config.noteWidget) }
    };
    j["clockShowSeconds"] = m_config.clockShowSeconds;
    j["clockUse12Hour"] = m_config.clockUse12Hour;
    j["musicShowLyrics"] = m_config.musicShowLyrics;
    j["noteText"] = WideToUtf8(m_config.noteText);
    j["weatherCity"] = WideToUtf8(m_config.weatherCity);
    j["weatherLat"] = m_config.weatherLat;
    j["weatherLon"] = m_config.weatherLon;
    j["weatherHasCoords"] = m_config.weatherHasCoords;
    j["wallpaper"] = {
        { "enabled", m_config.wallpaper.enabled },
        { "path", WideToUtf8(m_config.wallpaper.path) },
        { "fitMode", m_config.wallpaper.fitMode },
        { "volume", m_config.wallpaper.volume },
        { "pauseOnBattery", m_config.wallpaper.pauseOnBattery },
        { "shaderMode", m_config.wallpaper.shaderMode }
    };

    std::wstring tmpPath = m_configPath + L".tmp";
    {
        std::ofstream ofs(std::filesystem::path(tmpPath), std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return false;
        }
        std::string dump = j.dump(2);
        ofs.write(dump.data(), static_cast<std::streamsize>(dump.size()));
        if (!ofs.good()) {
            return false;
        }
    }

    return MoveFileExW(tmpPath.c_str(), m_configPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

bool ConfigManager::ExportToFile(const std::wstring& destPath) const {
    if (destPath.empty()) {
        return false;
    }
    Save();
    return CopyFileW(m_configPath.c_str(), destPath.c_str(), FALSE) != FALSE;
}

bool ConfigManager::ImportFromFile(const std::wstring& srcPath) {
    if (srcPath.empty() || !PathFileExistsW(srcPath.c_str())) {
        return false;
    }
    // 事务型导入：先在内存中完整校验解析，失败绝不破坏当前有效配置文件
    try {
        AppConfig candidate;
        if (!ParseFromPath(srcPath, candidate)) {
            return false;
        }
        if (!m_configPath.empty() && PathFileExistsW(m_configPath.c_str())) {
            const std::wstring bakPath = m_configPath + L".bak";
            CopyFileW(m_configPath.c_str(), bakPath.c_str(), FALSE);
        }
        m_config = std::move(candidate);
        return Save();
    } catch (...) {
        return false;
    }
}

void ConfigManager::SeedDefaultApps(AppConfig& cfg) const {
    cfg.dockInitialized = true;
    cfg.pinnedApps.clear();

    auto tryAdd = [&](const wchar_t* name, const wchar_t* envPath) {
        wchar_t expanded[MAX_PATH]{};
        if (ExpandEnvironmentStringsW(envPath, expanded, MAX_PATH) > 0 && PathFileExistsW(expanded)) {
            DockAppItem item;
            item.name = name;
            item.path = expanded;
            cfg.pinnedApps.push_back(std::move(item));
        }
    };

    tryAdd(L"文件资源管理器", L"%SystemRoot%\\explorer.exe");
    tryAdd(L"Microsoft Edge", L"%ProgramFiles(x86)%\\Microsoft\\Edge\\Application\\msedge.exe");
    tryAdd(L"记事本", L"%SystemRoot%\\System32\\notepad.exe");
    tryAdd(L"计算器", L"%SystemRoot%\\System32\\calc.exe");

    cfg.pinnedFolders.clear();
    wchar_t dlPath[MAX_PATH]{};
    if (ExpandEnvironmentStringsW(L"%USERPROFILE%\\Downloads", dlPath, MAX_PATH) > 0 && PathFileExistsW(dlPath)) {
        DockAppItem dl;
        dl.name = L"下载";
        dl.path = dlPath;
        cfg.pinnedFolders.push_back(std::move(dl));
    }
}

} // namespace lg
