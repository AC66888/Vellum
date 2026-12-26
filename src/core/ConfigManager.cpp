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

    std::ifstream ifs(std::filesystem::path(m_configPath), std::ios::binary);
    if (!ifs.is_open()) {
        SeedDefaultApps();
        Save();
        return true;
    }

    try {
        json j = json::parse(ifs);
        if (!j.is_object()) {
            throw std::runtime_error("root json is not object");
        }

        m_config.dockEnabled = j.value("dockEnabled", true);
        m_config.statusBarEnabled = j.value("statusBarEnabled", true);

        m_config.launcherOrder.clear();
        if (j.contains("launcherOrder") && j["launcherOrder"].is_array()) {
            for (const auto& v : j["launcherOrder"]) {
                if (v.is_string()) {
                    m_config.launcherOrder.push_back(v.get<std::string>());
                }
            }
        }

        m_config.taskbarOrder.clear();
        m_config.winbarPinnedApps.clear();
        const char* wbKey = j.contains("winbar_pinned_apps") ? "winbar_pinned_apps" : "taskbarOrder";
        if (j.contains(wbKey) && j[wbKey].is_array()) {
            for (const auto& v : j[wbKey]) {
                if (v.is_string()) {
                    const std::string s = v.get<std::string>();
                    m_config.taskbarOrder.push_back(s);
                    m_config.winbarPinnedApps.push_back(s);
                }
            }
        }

        m_config.onlineLyricsEnabled = j.value("onlineLyricsEnabled", true);
        m_config.enableNcmCdpSync = j.value("enableNcmCdpSync", false);

        m_config.dockOpacity = std::clamp(j.value("dockOpacity", 1.0f), 0.35f, 1.0f);
        m_config.dockCornerRadius = std::clamp(j.value("dockCornerRadius", 20.0f), 8.0f, 32.0f);
        m_config.iconSize = std::clamp(j.value("iconSize", 48.0f), 32.0f, 72.0f);
        m_config.maxScale = std::clamp(j.value("maxScale", 1.45f), 1.0f, 2.0f);
        m_config.bottomMargin = std::clamp(j.value("bottomMargin", 12), 0, 64);
        m_config.dockEdge = std::clamp(j.value("dockEdge", 0), 0, 3);
        m_config.dockPositionMode = std::clamp(j.value("dockPositionMode", 0), 0, 2);
        m_config.dockPositionOffset = std::clamp(j.value("dockPositionOffset", 0.0f), 0.0f, 50.0f);
        m_config.dockIconSpacing = std::clamp(j.value("dockIconSpacing", 10.0f), 4.0f, 24.0f);
        m_config.dockReach = std::clamp(j.value("dockReach", 2.8f), 1.6f, 4.0f);
        m_config.dockAutoHide = std::clamp(j.value("dockAutoHide", 0), 0, 1);
        m_config.dockReflection = j.value("dockReflection", false);
        m_config.dockReflectionRatio = std::clamp(j.value("dockReflectionRatio", 50.0f), 0.0f, 100.0f);

        m_config.autoStart = j.value("autoStart", false);
        m_config.hideSystemTaskbar = j.value("hideSystemTaskbar", false);
        m_config.reserveBarWorkArea = j.value("reserveBarWorkArea", true);
        m_config.hideSecondaryTaskbars = j.value("hideSecondaryTaskbars", false);

        m_config.themePreset = j.value("themePreset", std::string("frost"));
        m_config.unifiedBarMode = j.value("unifiedBarMode", true);
        m_config.bulgeEffect = j.value("bulgeEffect", true);
        m_config.excludeFromCapture = j.value("excludeFromCapture", false);
        m_config.winKeyLucentFirst = j.value("winKeyLucentFirst", false);

        m_config.hotkeyLauncher = j.value("hotkeyLauncher", std::string("alt+space"));
        m_config.hotkeyDock = j.value("hotkeyDock", std::string("win+insert"));
        m_config.hotkeyGlassTuner = j.value("hotkeyGlassTuner", std::string("ctrl+shift+g"));

        m_config.dockShowLaunchpad = j.value("dockShowLaunchpad", true);
        m_config.dockShowSettings = j.value("dockShowSettings", true);
        m_config.dockShowControlCenter = j.value("dockShowControlCenter", true);
        m_config.dockShowRecycleBin = j.value("dockShowRecycleBin", true);
        m_config.dockInitialized = j.value("dock_initialized", false);

        m_config.pinnedApps.clear();
        const char* dockKey = j.contains("dock_pinned_apps") ? "dock_pinned_apps" : "pinnedApps";
        if (j.contains(dockKey) && j[dockKey].is_array()) {
            m_config.dockInitialized = true;
            for (const auto& item : j[dockKey]) {
                if (!item.is_object()) continue;
                DockAppItem app;
                app.name = Utf8ToWide(item.value("name", ""));
                app.path = Utf8ToWide(item.value("path", ""));
                app.args = Utf8ToWide(item.value("args", ""));
                app.iconPath = Utf8ToWide(item.value("iconPath", ""));
                app.iconIndex = item.value("iconIndex", 0);
                if (!app.path.empty()) {
                    m_config.pinnedApps.push_back(std::move(app));
                }
            }
        } else if (!m_config.dockInitialized) {
            SeedDefaultApps();
            m_config.dockInitialized = true;
        }

        m_config.pinnedFolders.clear();
        if (j.contains("pinnedFolders") && j["pinnedFolders"].is_array()) {
            for (const auto& item : j["pinnedFolders"]) {
                if (!item.is_object()) continue;
                DockAppItem folder;
                folder.name = Utf8ToWide(item.value("name", ""));
                folder.path = Utf8ToWide(item.value("path", ""));
                folder.iconPath = Utf8ToWide(item.value("iconPath", ""));
                folder.iconIndex = item.value("iconIndex", 0);
                if (!folder.path.empty()) {
                    m_config.pinnedFolders.push_back(std::move(folder));
                }
            }
        } else {
            wchar_t dlPath[MAX_PATH]{};
            if (ExpandEnvironmentStringsW(L"%USERPROFILE%\\Downloads", dlPath, MAX_PATH) > 0 && PathFileExistsW(dlPath)) {
                DockAppItem dl;
                dl.name = L"下载";
                dl.path = dlPath;
                m_config.pinnedFolders.push_back(std::move(dl));
            }
        }

        if (j.contains("widgets") && j["widgets"].is_object()) {
            const auto& w = j["widgets"];
            auto loadWidget = [](const json& obj, WidgetConfig& cfg) {
                cfg.enabled = obj.value("enabled", true);
                cfg.locked = obj.value("locked", false);
                cfg.x = obj.value("x", -1);
                cfg.y = obj.value("y", -1);
            };
            if (w.contains("clock") && w["clock"].is_object()) {
                loadWidget(w["clock"], m_config.clockWidget);
            }
            if (w.contains("music") && w["music"].is_object()) {
                loadWidget(w["music"], m_config.musicWidget);
            }
            if (w.contains("lyric") && w["lyric"].is_object()) {
                loadWidget(w["lyric"], m_config.lyricWidget);
            }
        }

        m_config.weatherCity = Utf8ToWide(j.value("weatherCity", ""));
        m_config.weatherLat = j.value("weatherLat", 0.0);
        m_config.weatherLon = j.value("weatherLon", 0.0);
        m_config.weatherHasCoords = j.value("weatherHasCoords", false);

        if (j.contains("wallpaper") && j["wallpaper"].is_object()) {
            const auto& wp = j["wallpaper"];
            m_config.wallpaper.enabled = wp.value("enabled", false);
            m_config.wallpaper.path = Utf8ToWide(wp.value("path", ""));
            m_config.wallpaper.fitMode = std::clamp(wp.value("fitMode", 0), 0, 2);
            m_config.wallpaper.volume = std::clamp(wp.value("volume", 0.0f), 0.0f, 1.0f);
        }

        return true;
    } catch (...) {
        ifs.close();
        // 损坏的配置文件备份为 .invalid，再安全回落到默认值
        const std::wstring invalidPath = m_configPath + L".invalid";
        MoveFileExW(m_configPath.c_str(), invalidPath.c_str(), MOVEFILE_REPLACE_EXISTING);
        m_config = AppConfig{};
        SeedDefaultApps();
        Save();
        return false;
    }
}

bool ConfigManager::Save() const {
    if (m_configPath.empty()) {
        return false;
    }

    json j;
    j["dockEnabled"] = m_config.dockEnabled;
    j["statusBarEnabled"] = m_config.statusBarEnabled;
    j["launcherOrder"] = m_config.launcherOrder;
    j["taskbarOrder"] = m_config.taskbarOrder;
    j["onlineLyricsEnabled"] = m_config.onlineLyricsEnabled;
    j["enableNcmCdpSync"] = m_config.enableNcmCdpSync;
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
    j["themePreset"] = m_config.themePreset;
    j["unifiedBarMode"] = m_config.unifiedBarMode;
    j["bulgeEffect"] = m_config.bulgeEffect;
    j["excludeFromCapture"] = m_config.excludeFromCapture;
    j["winKeyLucentFirst"] = m_config.winKeyLucentFirst;
    j["hotkeyLauncher"] = m_config.hotkeyLauncher;
    j["hotkeyDock"] = m_config.hotkeyDock;
    j["hotkeyGlassTuner"] = m_config.hotkeyGlassTuner;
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
            { "x", cfg.x },
            { "y", cfg.y }
        };
    };
    j["widgets"] = {
        { "clock", serializeWidget(m_config.clockWidget) },
        { "music", serializeWidget(m_config.musicWidget) },
        { "lyric", serializeWidget(m_config.lyricWidget) }
    };
    j["weatherCity"] = WideToUtf8(m_config.weatherCity);
    j["weatherLat"] = m_config.weatherLat;
    j["weatherLon"] = m_config.weatherLon;
    j["weatherHasCoords"] = m_config.weatherHasCoords;
    j["wallpaper"] = {
        { "enabled", m_config.wallpaper.enabled },
        { "path", WideToUtf8(m_config.wallpaper.path) },
        { "fitMode", m_config.wallpaper.fitMode },
        { "volume", m_config.wallpaper.volume }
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
    if (!CopyFileW(srcPath.c_str(), m_configPath.c_str(), FALSE)) {
        return false;
    }
    return LoadFromPath(m_configPath);
}

void ConfigManager::SeedDefaultApps() {
    m_config.dockInitialized = true;
    m_config.pinnedApps.clear();

    auto tryAdd = [this](const wchar_t* name, const wchar_t* envPath) {
        wchar_t expanded[MAX_PATH]{};
        if (ExpandEnvironmentStringsW(envPath, expanded, MAX_PATH) > 0 && PathFileExistsW(expanded)) {
            DockAppItem item;
            item.name = name;
            item.path = expanded;
            m_config.pinnedApps.push_back(std::move(item));
        }
    };

    tryAdd(L"文件资源管理器", L"%SystemRoot%\\explorer.exe");
    tryAdd(L"Microsoft Edge", L"%ProgramFiles(x86)%\\Microsoft\\Edge\\Application\\msedge.exe");
    tryAdd(L"记事本", L"%SystemRoot%\\System32\\notepad.exe");
    tryAdd(L"计算器", L"%SystemRoot%\\System32\\calc.exe");

    m_config.pinnedFolders.clear();
    wchar_t dlPath[MAX_PATH]{};
    if (ExpandEnvironmentStringsW(L"%USERPROFILE%\\Downloads", dlPath, MAX_PATH) > 0 && PathFileExistsW(dlPath)) {
        DockAppItem dl;
        dl.name = L"下载";
        dl.path = dlPath;
        m_config.pinnedFolders.push_back(std::move(dl));
    }
}

} // namespace lg
