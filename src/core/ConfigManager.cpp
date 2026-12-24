#include "core/ConfigManager.h"

#include <windows.h>
#include <shlwapi.h>
#include <nlohmann/json.hpp>
#include <fstream>
#include <filesystem>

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
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::filesystem::path dir = std::filesystem::path(exePath).parent_path();
    m_configPath = (dir / L"config.json").wstring();

    std::ifstream ifs(std::filesystem::path(m_configPath), std::ios::binary);
    if (!ifs.is_open()) {
        SeedDefaultApps();
        Save();
        return true;
    }

    try {
        json j = json::parse(ifs);
        m_config.dockEnabled = j.value("dockEnabled", true);
        m_config.statusBarEnabled = j.value("statusBarEnabled", true);
        m_config.islandEnabled = j.value("islandEnabled", true);
        m_config.islandPinned = j.value("islandPinned", false);
    m_config.islandScale = std::clamp(j.value("islandScale", 1.0f), 0.8f, 1.4f);
    m_config.islandOLEDShift = j.value("islandOLEDShift", 0);
    m_config.islandOcclusionAvoid = j.value("islandOcclusionAvoid", 1);
        m_config.islandEdge = std::clamp(j.value("islandEdge", 0), 0, 3);
        m_config.islandShowClock = j.value("islandShowClock", 1);
        m_config.islandShowBattery = j.value("islandShowBattery", 1);
        m_config.islandShowLyric = j.value("islandShowLyric", 1);
        m_config.islandSlotOrder = j.value("islandSlotOrder", std::string("mail,focus,music,clock"));
        m_config.launcherOrder.clear();
        if (j.contains("launcherOrder") && j["launcherOrder"].is_array()) {
            for (const auto& v : j["launcherOrder"]) {
                if (v.is_string()) {
                    m_config.launcherOrder.push_back(v.get<std::string>());
                }
            }
        }
        m_config.taskbarOrder.clear();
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
        m_config.islandPetEnabled = j.value("islandPetEnabled", true);
        m_config.onlineLyricsEnabled = j.value("onlineLyricsEnabled", true);
        m_config.aiRefreshMinutes = j.value("aiRefreshMinutes", 5);
        m_config.mailRefreshMinutes = j.value("mailRefreshMinutes", 3);
        m_config.dockOpacity = j.value("dockOpacity", 1.0f);
        m_config.dockCornerRadius = j.value("dockCornerRadius", 20.0f);
        m_config.iconSize = j.value("iconSize", 48.0f);
        m_config.maxScale = j.value("maxScale", 1.45f);
        m_config.bottomMargin = j.value("bottomMargin", 12);
        m_config.dockEdge = j.value("dockEdge", 0);
        m_config.dockPositionMode = j.value("dockPositionMode", 0);
        m_config.dockPositionOffset = j.value("dockPositionOffset", 0.0f);
        m_config.dockIconSpacing = j.value("dockIconSpacing", 10.0f);
        m_config.dockReach = j.value("dockReach", 2.8f);
    m_config.dockAutoHide = j.value("dockAutoHide", 0);
        m_config.dockReflection = j.value("dockReflection", false);
        m_config.dockReflectionRatio = j.value("dockReflectionRatio", 50.0f);
        m_config.autoStart = j.value("autoStart", false);
        m_config.hideSystemTaskbar = j.value("hideSystemTaskbar", false);
        m_config.themePreset = j.value("themePreset", std::string("frost"));
        m_config.unifiedBarMode = j.value("unifiedBarMode", true);
        m_config.bulgeEffect = j.value("bulgeEffect", true);
        m_config.excludeFromCapture = j.value("excludeFromCapture", false);
        m_config.winKeyLucentFirst = j.value("winKeyLucentFirst", false);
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
            m_config.wallpaper.fitMode = wp.value("fitMode", 0);
            m_config.wallpaper.volume = wp.value("volume", 0.0f);
        }
        m_config.aiAccounts.clear();
        if (j.contains("aiAccounts") && j["aiAccounts"].is_array()) {
            for (const auto& item : j["aiAccounts"]) {
                AiAccountConfig acc;
                acc.id = Utf8ToWide(item.value("id", ""));
                acc.name = Utf8ToWide(item.value("name", ""));
                acc.preset = Utf8ToWide(item.value("preset", ""));
                acc.mode = item.value("mode", 0);
                acc.endpointUrl = Utf8ToWide(item.value("endpointUrl", ""));
                acc.authHeader = Utf8ToWide(item.value("authHeader", "Authorization"));
                acc.usedPath = Utf8ToWide(item.value("usedPath", ""));
                acc.limitPath = Utf8ToWide(item.value("limitPath", ""));
                acc.remainPath = Utf8ToWide(item.value("remainPath", ""));
                acc.resetPath = Utf8ToWide(item.value("resetPath", ""));
                acc.unit = Utf8ToWide(item.value("unit", "$"));
                acc.subCycleHours = item.value("subCycleHours", 5);
                acc.subAnchorEpoch = item.value("subAnchorEpoch", static_cast<int64_t>(0));
                acc.subUsedCount = item.value("subUsedCount", 0);
                acc.subLimitCount = item.value("subLimitCount", 50);
                if (!acc.id.empty() && !acc.name.empty()) {
                    m_config.aiAccounts.push_back(std::move(acc));
                }
            }
        }
        m_config.mailAccounts.clear();
        if (j.contains("mailAccounts") && j["mailAccounts"].is_array()) {
            for (const auto& item : j["mailAccounts"]) {
                MailAccountConfig m;
                m.id = Utf8ToWide(item.value("id", ""));
                m.label = Utf8ToWide(item.value("label", ""));
                m.imapHost = Utf8ToWide(item.value("imapHost", ""));
                m.imapPort = item.value("imapPort", 993);
                m.email = Utf8ToWide(item.value("email", ""));
                m.webmailUrl = Utf8ToWide(item.value("webmailUrl", ""));
                if (!m.id.empty() && !m.email.empty() && !m.imapHost.empty()) {
                    m_config.mailAccounts.push_back(std::move(m));
                }
            }
        }
        return true;
    } catch (...) {
        SeedDefaultApps();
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
    j["islandEnabled"] = m_config.islandEnabled;
    j["islandPinned"] = m_config.islandPinned;
    j["islandScale"] = m_config.islandScale;
    j["islandOLEDShift"] = m_config.islandOLEDShift;
    j["islandOcclusionAvoid"] = m_config.islandOcclusionAvoid;
        j["islandEdge"] = m_config.islandEdge;
        j["islandShowClock"] = m_config.islandShowClock;
        j["islandShowBattery"] = m_config.islandShowBattery;
        j["islandShowLyric"] = m_config.islandShowLyric;
        j["islandSlotOrder"] = m_config.islandSlotOrder;
        j["launcherOrder"] = m_config.launcherOrder;
        j["taskbarOrder"] = m_config.taskbarOrder;
    j["islandPetEnabled"] = m_config.islandPetEnabled;
    j["onlineLyricsEnabled"] = m_config.onlineLyricsEnabled;
    j["aiRefreshMinutes"] = m_config.aiRefreshMinutes;
    j["mailRefreshMinutes"] = m_config.mailRefreshMinutes;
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
    j["themePreset"] = m_config.themePreset;
    j["unifiedBarMode"] = m_config.unifiedBarMode;
    j["bulgeEffect"] = m_config.bulgeEffect;
    j["excludeFromCapture"] = m_config.excludeFromCapture;
    j["winKeyLucentFirst"] = m_config.winKeyLucentFirst;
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

    json aiArr = json::array();
    for (const auto& acc : m_config.aiAccounts) {
        aiArr.push_back({
            { "id", WideToUtf8(acc.id) },
            { "name", WideToUtf8(acc.name) },
            { "preset", WideToUtf8(acc.preset) },
            { "mode", acc.mode },
            { "endpointUrl", WideToUtf8(acc.endpointUrl) },
            { "authHeader", WideToUtf8(acc.authHeader) },
            { "usedPath", WideToUtf8(acc.usedPath) },
            { "limitPath", WideToUtf8(acc.limitPath) },
            { "remainPath", WideToUtf8(acc.remainPath) },
            { "resetPath", WideToUtf8(acc.resetPath) },
            { "unit", WideToUtf8(acc.unit) },
            { "subCycleHours", acc.subCycleHours },
            { "subAnchorEpoch", acc.subAnchorEpoch },
            { "subUsedCount", acc.subUsedCount },
            { "subLimitCount", acc.subLimitCount }
        });
    }
    j["aiAccounts"] = std::move(aiArr);

    json mailArr = json::array();
    for (const auto& m : m_config.mailAccounts) {
        mailArr.push_back({
            { "id", WideToUtf8(m.id) },
            { "label", WideToUtf8(m.label) },
            { "imapHost", WideToUtf8(m.imapHost) },
            { "imapPort", m.imapPort },
            { "email", WideToUtf8(m.email) },
            { "webmailUrl", WideToUtf8(m.webmailUrl) }
        });
    }
    j["mailAccounts"] = std::move(mailArr);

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
    return Load();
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
